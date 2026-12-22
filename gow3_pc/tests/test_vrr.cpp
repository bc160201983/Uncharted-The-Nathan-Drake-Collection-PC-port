// SPDX-License-Identifier: GPL-2.0-or-later
// Pure-header tests for VRR optimization (Special K formula + user lock/VSync policy), display
// paced following at exact 60 Hz, and the overlay status line.
#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>
#include "gow3_vrr.h"
#include "gow3_perf_stats.h"

static bool Near(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

int main() {
    using namespace Gow3Vrr;
    // Special K main: dVrr = R - R^2/3600; dVrr -= 0.005*dVrr + 0.0015; gated to <= 120 Hz.
    assert(Near(OptimalFps(60.0), 58.7035));
    assert(Near(OptimalFps(75.0), 73.0688125));
    assert(Near(OptimalFps(100.0), 96.73461111111111));
    assert(Near(OptimalFps(120.0), 115.4185));
    assert(Near(OptimalFps(59.94),
                59.94 - (59.94 * 59.94) / 3600.0 -
                    0.005 * (59.94 - (59.94 * 59.94) / 3600.0) - 0.0015));
    // No derived cap above 120 Hz or for invalid refresh rates.
    assert(OptimalFps(120.001) == 0.0);
    assert(OptimalFps(144.0) == 0.0);
    assert(OptimalFps(0.0) == 0.0);
    assert(OptimalFps(-60.0) == 0.0);

    // VRR enabled replaces an uncapped or higher user lock with the optimum...
    FrameLimit l = ChooseLimit(true, 120.0, 120);
    assert(l.vrr_capped && l.requested_fps == 120 && Near(l.fps, 115.4185));
    l = ChooseLimit(true, 120.0, 0);
    assert(l.vrr_capped && l.requested_fps == 0 && Near(l.fps, 115.4185));
    l = ChooseLimit(true, 60.0, 60);
    assert(l.vrr_capped && Near(l.fps, 58.7035));
    // ...but never overrides a lower explicit frame lock.
    l = ChooseLimit(true, 120.0, 100);
    assert(!l.vrr_capped && l.requested_fps == 100 && l.fps == 100.0);
    l = ChooseLimit(true, 60.0, 30);
    assert(!l.vrr_capped && l.fps == 30.0);
    l = ChooseLimit(true, 120.0, 115);
    assert(!l.vrr_capped && l.fps == 115.0);
    // Strictly greater than the optimum is capped; equal is already the same limit.
    l = ChooseLimit(true, 120.0, 116);
    assert(l.vrr_capped && Near(l.fps, 115.4185));
    // VRR disabled, or refresh above 120 Hz, leaves the user's lock untouched.
    l = ChooseLimit(false, 120.0, 120);
    assert(!l.vrr_capped && l.fps == 120.0);
    l = ChooseLimit(true, 144.0, 120);
    assert(!l.vrr_capped && l.fps == 120.0);
    l = ChooseLimit(true, 144.0, 0);
    assert(!l.vrr_capped && l.fps == 0.0);

    // VRR locks VSync on; turning it off restores the stored choice.
    assert(!EffectiveVsync(false, false));
    assert(EffectiveVsync(true, false));
    assert(EffectiveVsync(false, true));
    assert(EffectiveVsync(true, true));

    // Fractional frame period: 60 Hz exact truncates to 16,666,666 ns as before; VRR 120 is
    // slightly longer (lower FPS) than the display period.
    assert(FramePeriodNs(60.0) == 16'666'666);
    assert(FramePeriodNs(0.0) == 0);
    const auto vrr120_period = FramePeriodNs(OptimalFps(120.0));
    assert(vrr120_period > 8'664'000 && vrr120_period < 8'665'000);
    const auto vrr60_period = FramePeriodNs(OptimalFps(60.0));
    assert(vrr60_period > 17'000'000 && vrr60_period < 17'100'000);

    // Flip mode detection names (fed from the chosen Vulkan present mode).
    assert(IsFlipModel(FlipFifo) && IsFlipModel(FlipMailbox) && IsFlipModel(FlipImmediate));
    assert(!IsFlipModel(FlipUnknown));
    assert(std::string(FlipModeName(FlipMailbox)) == "Mailbox flip");

    // Regression: exact 60.000 Hz display-following pacing must be a mode, not a period-duration
    // comparison. On an exact 60 Hz monitor with a 120 limit + VSync, display following is on.
    using Gow3Pacing::FollowsDisplayPeriod;
    assert(FollowsDisplayPeriod(true, true, 60.0, 120.0));
    assert(FollowsDisplayPeriod(true, true, 60.0, 60.0));
    assert(FollowsDisplayPeriod(true, true, 60.0, 0.0));
    assert(FollowsDisplayPeriod(true, true, 75.0, 120.0));
    assert(!FollowsDisplayPeriod(true, false, 60.0, 120.0));
    assert(!FollowsDisplayPeriod(false, true, 60.0, 120.0));
    assert(!FollowsDisplayPeriod(true, true, 144.0, 120.0));
    // A VRR limit below refresh does not use the display-period following path; its fast
    // vblank + fractional frame_period handles it instead.
    assert(!FollowsDisplayPeriod(true, true, 120.0, 115.4185));

    // Overlay line (Latency item carries VRR status when enabled; absent when off).
    namespace P = Gow3PerfStats;
    P::Sample s;
    s.latency = "NVIDIA Reflex";
    s.vrr = "VRR 115.42 FPS (VSync on, FIFO flip)";
    assert(P::Format(s, P::Latency, true) ==
           "NVIDIA Reflex   VRR 115.42 FPS (VSync on, FIFO flip)");
    s.vrr.clear();
    assert(P::Format(s, P::Latency, true) == "NVIDIA Reflex");

    std::puts("VRR/pacing: PASS");
}
