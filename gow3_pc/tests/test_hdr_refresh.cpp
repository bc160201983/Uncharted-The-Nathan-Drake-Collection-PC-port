// SPDX-License-Identifier: GPL-2.0-or-later
// 0.9.0's HDR support poll ran a WSI surface-format query on the present thread every 500 ms.
// The event-driven policy must never query in steady state, only on a rising HDR request or a
// real display/HDR state change.
#include <cassert>
#include <cstdio>
#include "video_core/renderer_vulkan/hdr_refresh.h"

int main() {
    using Vulkan::HdrRefresh::Policy;
    Policy p;
    // Default SDR session: SetHDR(false) runs before every present. None of them query formats.
    assert(!p.HdrRequested());
    for (int i = 0; i < 10000; ++i) {
        assert(!p.ShouldQuery(false));
    }

    // A display/HDR event forces exactly one query, then steady SDR stays quiet again.
    assert(p.ShouldQuery(false, true));
    assert(!p.ShouldQuery(false, false));
    assert(!p.ShouldQuery(false, false));

    // Turning HDR on queries once (to see whether the surface offers HDR10 now).
    assert(p.ShouldQuery(true, false));
    assert(p.HdrRequested());
    // Every following frame with HDR still on must not query the surface formats again.
    for (int i = 0; i < 10000; ++i) {
        assert(!p.ShouldQuery(true, false));
    }

    // A real HDR-state/monitor change re-queries even while HDR stays requested (e.g. Windows
    // HDR switched off behind the game), once per event.
    assert(p.ShouldQuery(true, true));
    assert(!p.ShouldQuery(true, false));

    // Turning HDR off needs no query: cached support is enough to go back to SDR.
    assert(!p.ShouldQuery(false, false));
    assert(!p.HdrRequested());
    assert(!p.ShouldQuery(false, false));
    // Turning it back on is a fresh rising request.
    assert(p.ShouldQuery(true, false));
    assert(!p.ShouldQuery(true, false));

    // Forced event at the same moment as the first HDR enable consumes both reasons in one query.
    Policy both;
    assert(both.ShouldQuery(true, true));
    assert(!both.ShouldQuery(true, false));

    std::puts("HDR refresh policy: PASS (event-driven; no periodic surface-format query)");
}
