// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include "gpu/shadps4/video_core/renderer_vulkan/hud_layout.h"
#include "test_environment.h"

static bool near(float a, float b, float eps = 0.0f) {
    return std::fabs(a - b) < (eps > 0.0f ? eps : 1e-3f);
}

static Vulkan::HudLayout::Extent E(bool valid, float min_x, float max_x, float min_y,
                                   float max_y) {
    return Vulkan::HudLayout::Extent{valid, min_x, max_x, min_y, max_y};
}

static bool x_anchor(const Vulkan::HudLayout::Placement& p, Vulkan::HudLayout::Anchor anchor) {
    return p.anchor == anchor;
}

static bool y_mode(const Vulkan::HudLayout::Placement& p, Vulkan::HudLayout::Vertical vertical) {
    return p.vertical == vertical;
}

int main() {
    using namespace Vulkan::HudLayout;
    const float hud = 16.0f / 9.0f;
    // 32:9 halves the HUD width, 21:9 (2560x1080) by 0.75; 16:9, 16:10 and an off setting keep it.
    assert(near(Factor(hud, 5120, 1440), 0.5f));
    assert(near(Factor(hud, 3408, 960), hud / (3408.0f / 960.0f)));
    assert(near(Factor(hud, 2560, 1080), 0.75f));
    assert(Factor(hud, 1920, 1080) == 1.0f && Factor(hud, 1280, 800) == 1.0f);
    assert(Factor(0.0f, 5120, 1440) == 1.0f);
    // Below 16:9 the UI is squeezed vertically instead: 16:10 (1280x800) is 0.9 of 16:9.
    assert(near(FactorY(hud, 1280, 800), 0.9f));
    assert(near(FactorY(hud, 1920, 1200), 0.9f));
    assert(FactorY(hud, 1920, 1080) == 1.0f && FactorY(hud, 2560, 1080) == 1.0f);
    assert(FactorY(0.0f, 1280, 800) == 1.0f);
    // Vertical placement: centred by default, anchored to the top (Min) or bottom (Max) edge, or
    // untouched for a full-height draw.
    assert(near(PlaceY(0.0f, 800.0f, 0.9f), 40.0f));
    assert(near(PlaceY(400.0f, 800.0f, 0.9f), 400.0f));
    assert(near(PlaceY(800.0f, 800.0f, 0.9f), 760.0f));
    assert(near(PlaceY(0.0f, 800.0f, 0.9f, Vertical::Min), 0.0f));
    assert(near(PlaceY(400.0f, 800.0f, 0.9f, Vertical::Min), 360.0f));
    assert(near(PlaceY(800.0f, 800.0f, 0.9f, Vertical::Min), 720.0f));
    assert(near(PlaceY(0.0f, 800.0f, 0.9f, Vertical::Max), 80.0f));
    assert(near(PlaceY(400.0f, 800.0f, 0.9f, Vertical::Max), 440.0f));
    assert(near(PlaceY(800.0f, 800.0f, 0.9f, Vertical::Max), 800.0f));
    assert(near(PlaceY(123.0f, 800.0f, 0.5f, Vertical::Full), 123.0f));
    const auto rows_all = ScissorY(0, 800, 800, 0.9f);
    assert(rows_all.y0 == 40 && rows_all.y1 == 760);
    const auto rows_part = ScissorY(100, 200, 800, 0.9f);
    assert(rows_part.y0 == 130 && rows_part.y1 == 220);
    const auto rows_none = ScissorY(100, 200, 800, 1.0f);
    assert(rows_none.y0 == 100 && rows_none.y1 == 200);
    // A full-height wipe keeps its rows; an edge-anchored bar stays at its edge.
    const auto rows_full = ScissorY(100, 200, 800, 0.9f, Vertical::Full);
    assert(rows_full.y0 == 100 && rows_full.y1 == 200);
    const auto rows_top = ScissorY(0, 200, 800, 0.9f, Vertical::Min);
    assert(rows_top.y0 == 0 && rows_top.y1 == 180);
    const auto rows_bottom = ScissorY(600, 800, 800, 0.9f, Vertical::Max);
    assert(rows_bottom.y0 == 620 && rows_bottom.y1 == 800);
    // The full-target viewport becomes the centred 16:9 area: 1280..3840 of 5120.
    const auto full = Viewport(0, 5120, 5120, 0.5f);
    assert(near(full.x, 1280) && near(full.width, 2560));
    // A viewport twice the target (a full-width quad drawn 1/k wider) fills the target again.
    const auto wide = Viewport(-1280, 7680, 5120, 0.5f);
    assert(near(wide.x, 1280 - 1280 * 0.5f) && near(wide.width, 3840));
    // A full scissor stays (full-width quads are drawn wider and must not be cut); a narrower one
    // follows the viewport.
    const auto all = Scissor(0, 5120, 5120, 1440, 0.5f);
    assert(all.x0 == 0 && all.x1 == 5120);
    const auto part = Scissor(0, 2560, 5120, 1440, 0.5f);
    assert(part.x0 == 1280 && part.x1 == 2560);
    const auto none = Scissor(100, 200, 5120, 1440, 1.0f);
    assert(none.x0 == 100 && none.x1 == 200);
    SetTestEnv("GOW3_HUD_ASPECT", "16:9");
    assert(near(AspectFromEnv(), hud));
    SetTestEnv("GOW3_HUD_ASPECT", "1.7777778");
    assert(near(AspectFromEnv(), hud));
    SetTestEnv("GOW3_HUD_ASPECT", nullptr);
    assert(AspectFromEnv() == 0.0f);
    assert(CompositeFromEnv() == 0x749bbec9ull);
    // Which draws are the HUD's: in-game over the tonemapped frame (indexed, and not-indexed
    // candidates by extent), draw menus after the copy into the display buffer.
    Tracker t;
    const uint64_t frame = 0x1000, display = 0x2000, scene = 0x3000;
    assert(!t.Draw(0xabc, scene, false, true));                 // the scene
    assert(!t.Draw(0x484cdbf5, frame, false, false));           // tonemap
    assert(t.Draw(0x111, frame, false, true));                  // HUD quad over the frame
    assert(t.Draw(0x222, frame, false, false));                 // non-indexed candidate
    assert(!t.Draw(0x333, scene, false, true));                 // offscreen work: not the HUD
    assert(t.Draw(0x111, frame, false, true));                  // still over the frame
    assert(!t.Draw(0x749bbec9, display, true, false));          // the copy: full width
    assert(t.Draw(0x444, display, true, true));                 // menu after the copy
    assert(!t.Draw(0x333, scene, false, true));
    assert(t.Draw(0x444, display, true, false));                // still after the copy
    assert(!t.Draw(0x484cdbf5, frame, false, false));           // next frame
    assert(!t.Draw(0x444, display, true, true));                // display draw before the copy
    assert(t.frames == 2 && t.over_frame_draws == 2 && t.over_frame_skipped == 1);
    // Anchors and vertical fitting from a draw's extent: NDC [-1, 1], the 1280x720 UI space
    // (any coordinate beyond +-4), or a normalized [0, 1] full-target fade.
    assert(x_anchor(Classify(E(true, -1, 1, -1, 1), false), Anchor::Full) &&
           y_mode(Classify(E(true, -1, 1, -1, 1), false), Vertical::Full)); // full-target fade
    const auto banner = Classify(E(true, -1, 1, -0.2f, 0.2f), false);
    assert(x_anchor(banner, Anchor::Full) && y_mode(banner, Vertical::Centre)); // full-width bar
    const auto wipe = Classify(E(true, -0.5f, 0.2f, -1, 1), false);
    assert(x_anchor(wipe, Anchor::Centre) && y_mode(wipe, Vertical::Full)); // full-height wipe
    const auto side = Classify(E(true, -0.9f, -0.1f, -1, 1), true);
    assert(x_anchor(side, Anchor::Left) && y_mode(side, Vertical::Full)); // wide side panel
    // Guest clip-space y is +1 at the top; UI-space y is top-left pixels.
    const auto top = Classify(E(true, -1, 1, 0.5f, 1), false);
    assert(x_anchor(top, Anchor::Full) && y_mode(top, Vertical::Min)); // top-edge banner
    const auto bottom = Classify(E(true, -1, 1, -1, -0.5f), false);
    assert(x_anchor(bottom, Anchor::Full) && y_mode(bottom, Vertical::Max)); // bottom-edge banner
    const auto mid = Classify(E(true, -0.2f, 0.2f, -0.2f, 0.2f), false);
    assert(x_anchor(mid, Anchor::Centre) && y_mode(mid, Vertical::Centre));
    // Depth-tested 3D menu content (the treasure model in the Treasures screen) has model-space
    // vertices, not UI coordinates; it is fitted centred like the surrounding menu, whatever
    // those vertices read as on a given frame.
    const auto menu_model = Centred();
    assert(x_anchor(menu_model, Anchor::Centre) && y_mode(menu_model, Vertical::Centre));
    for (const auto [w, h] : {std::array<uint32_t, 2>{1728, 1080},
                              std::array<uint32_t, 2>{2560, 1600}}) {
        const auto model_fit = Fit(hud, w, h, 0, 0, menu_model.anchor, menu_model.vertical);
        assert(model_fit.x == 1.0f && near(model_fit.y, 0.9f));
    }
    // A non-indexed draw over the frame can be a post-process/full-screen pass: only a typed
    // position attribute in the 1280x720 UI space is fitted; clip-space or normalized passes
    // (and a draw without typed positions) keep the whole target.
    const auto ui_quad = OverFramePlacement(E(true, 60, 380, 100, 200), true);
    assert(x_anchor(ui_quad, Anchor::Centre) && y_mode(ui_quad, Vertical::Centre));
    const auto ui_full_pass = OverFramePlacement(E(true, 0, 1280, 0, 720), true);
    assert(x_anchor(ui_full_pass, Anchor::Full) && y_mode(ui_full_pass, Vertical::Full));
    const auto ndc_pass = OverFramePlacement(E(true, -0.9f, -0.5f, -0.2f, 0.2f), true);
    assert(x_anchor(ndc_pass, Anchor::Full) && y_mode(ndc_pass, Vertical::Full));
    const auto unit_pass = OverFramePlacement(E(true, 0, 1, 0, 1), true);
    assert(x_anchor(unit_pass, Anchor::Full) && y_mode(unit_pass, Vertical::Full));
    const auto untyped_quad = OverFramePlacement(E(true, 60, 380, 100, 200), false);
    assert(x_anchor(untyped_quad, Anchor::Full) && y_mode(untyped_quad, Vertical::Full));
    const auto unknown_quad = OverFramePlacement(E(false, 0, 0, 0, 0), true);
    assert(x_anchor(unknown_quad, Anchor::Full) && y_mode(unknown_quad, Vertical::Full));
    // UI space: x 0..1280 and y 0..720 map to -1..1.
    const auto ui_full = Classify(E(true, 0, 1280, 0, 720), true);
    assert(x_anchor(ui_full, Anchor::Full) && y_mode(ui_full, Vertical::Full));
    const auto ui_bar = Classify(E(true, 0, 1280, 300, 500), false);
    assert(x_anchor(ui_bar, Anchor::Full) && y_mode(ui_bar, Vertical::Centre));
    const auto ui_wipe = Classify(E(true, 0, 400, 0, 720), false);
    assert(x_anchor(ui_wipe, Anchor::Centre) && y_mode(ui_wipe, Vertical::Full));
    const auto ui_top = Classify(E(true, 0, 1280, 0, 100), false);
    assert(x_anchor(ui_top, Anchor::Full) && y_mode(ui_top, Vertical::Min));
    const auto ui_bottom = Classify(E(true, 0, 1280, 620, 720), false);
    assert(x_anchor(ui_bottom, Anchor::Full) && y_mode(ui_bottom, Vertical::Max));
    // NDC input: the horizontal anchors, as before, plus the vertical mode.
    const auto left = Classify(E(true, -0.9f, -0.5f, -0.2f, 0.2f), true);
    assert(x_anchor(left, Anchor::Left) && y_mode(left, Vertical::Centre));
    const auto ui_left = Classify(E(true, 60, 380, 100, 200), true);
    assert(x_anchor(ui_left, Anchor::Left) && y_mode(ui_left, Vertical::Centre));
    assert(x_anchor(Classify(E(true, 0.5f, 0.9f, -0.2f, 0.2f), true), Anchor::Right));
    assert(x_anchor(Classify(E(true, -0.5f, 0.5f, -0.2f, 0.2f), true), Anchor::Centre));
    assert(x_anchor(Classify(E(true, -0.9f, -0.2f, -0.2f, 0.2f), true), Anchor::Left));
    assert(x_anchor(Classify(E(true, 0.2f, 0.9f, -0.2f, 0.2f), true), Anchor::Right));
    assert(x_anchor(Classify(E(true, -0.9f, 0.4f, -0.2f, 0.2f), true), Anchor::Centre));
    // A normalized [0, 1] x [0, 1] quad is a full-target fade, not the right/top quadrant; an NDC
    // top half (x -1..1, y 0..1) is not mistaken for it.
    const auto unit = Classify(E(true, 0, 1, 0, 1), false);
    assert(x_anchor(unit, Anchor::Full) && y_mode(unit, Vertical::Full));
    const auto half = Classify(E(true, -1, 1, 0, 1), false);
    assert(x_anchor(half, Anchor::Full) && y_mode(half, Vertical::Min));
    // Unknown/invalid extent keeps the whole target (so a full-screen draw never uncovers edges).
    for (const auto& p : {Classify(E(false, 0, 0, 0, 0), true),
                          Classify(E(true, 1, -1, 0, 0), false),
                          Classify(E(true, 0, 0, 1, -1), false)}) {
        assert(x_anchor(p, Anchor::Full) && y_mode(p, Vertical::Full));
    }
    // Placement at 32:9 (k = 0.5) in a 5120-wide target.
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Centre), 1280) && near(Place(5120, 5120, 1440, 0.5f, Anchor::Centre), 3840));
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Left), 0) && near(Place(5120, 5120, 1440, 0.5f, Anchor::Left), 2560));
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Right), 2560) && near(Place(5120, 5120, 1440, 0.5f, Anchor::Right), 5120));
    assert(near(Place(1000, 5120, 1440, 0.5f, Anchor::Full), 1000));
    // 32:9 (5120x1440) with a 21:9 area (3360 wide): edges at 880 and 4240.
    const float a219 = 7.0f / 3.0f;
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Left, a219), 880));
    assert(near(Place(5120, 5120, 1440, 0.5f, Anchor::Left, a219), 880 + 2560));
    assert(near(Place(5120, 5120, 1440, 0.5f, Anchor::Right, a219), 4240));
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Right, a219), 4240 - 2560));
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Centre, a219), 1280));
    assert(near(Place(0, 5120, 1440, 0.5f, Anchor::Left, 0.0f), 0));       // screen edges
    // 21:9 screen (3440x1440), k = 0.7757 (16:9 of 21:9): area 0 = the screen, an area wider than
    // the screen is clamped to it.
    const float k219 = Factor(16.0f / 9.0f, 3440, 1440);
    assert(near(Place(0, 3440, 1440, k219, Anchor::Left, 0.0f), 0));
    assert(near(Place(3440, 3440, 1440, k219, Anchor::Right, 0.0f), 3440));
    assert(near(Place(0, 3440, 1440, k219, Anchor::Left, 32.0f / 9.0f), 0));
    assert(near(Place(3440, 3440, 1440, k219, Anchor::Right, 32.0f / 9.0f), 3440));
    SetTestEnv("GOW3_HUD_WIDE_ASPECT", "21:9");
    assert(near(AspectFromEnv("GOW3_HUD_WIDE_ASPECT"), 7.0f / 3.0f));
    SetTestEnv("GOW3_HUD_WIDE_ASPECT", nullptr);
    assert(AspectFromEnv("GOW3_HUD_WIDE_ASPECT") == 0.0f);
    const auto left_scissor = Scissor(0, 2560, 5120, 1440, 0.5f, Anchor::Left);
    assert(left_scissor.x0 == 0 && left_scissor.x1 == 1280);
    // The correction aspect is the final output image, not the target the UI is drawn into
    // before a nonuniform scale: 1280x720 render -> 1280x800 output squeezes 0.9 vertically; the
    // reverse (1280x800 render -> 1280x720 output) keeps 1.0. Full-width/full-height draws stay
    // unsqueezed on their full axis; a full-width bar still squeezes vertically at 16:10.
    const auto render169_out1610 =
        Fit(hud, 1280, 720, 1280, 800, Anchor::Centre, Vertical::Centre);
    assert(render169_out1610.x == 1.0f && near(render169_out1610.y, 0.9f));
    const auto render1610_out169 =
        Fit(hud, 1280, 800, 1280, 720, Anchor::Centre, Vertical::Centre);
    assert(render1610_out169.x == 1.0f && render1610_out169.y == 1.0f);
    const auto bar_1610 = Fit(hud, 1280, 720, 1280, 800, Anchor::Full, Vertical::Centre);
    assert(bar_1610.x == 1.0f && near(bar_1610.y, 0.9f));
    const auto wipe_1610 = Fit(hud, 1280, 720, 1280, 800, Anchor::Centre, Vertical::Full);
    assert(wipe_1610.x == 1.0f && wipe_1610.y == 1.0f);
    const auto full_1610 = Fit(hud, 1280, 720, 1280, 800, Anchor::Full, Vertical::Full);
    assert(full_1610.x == 1.0f && full_1610.y == 1.0f);
    const auto uw = Fit(hud, 1280, 720, 2560, 1080, Anchor::Centre, Vertical::Centre);
    assert(near(uw.x, 0.75f) && uw.y == 1.0f);
    const auto target_out = OutputAspectTarget(1280, 720, 1280, 800);
    assert(target_out.width == 1280 && target_out.height == 800);
    const auto target_draw = OutputAspectTarget(1280, 720, 0, 0);
    assert(target_draw.width == 1280 && target_draw.height == 720);
    // Half floats.
    assert(HalfToFloat(0x0000) == 0.0f && HalfToFloat(0x3c00) == 1.0f && HalfToFloat(0xbc00) == -1.0f);
    assert(HalfToFloat(0x4000) == 2.0f && HalfToFloat(0x3800) == 0.5f && HalfToFloat(0x5640) == 100.0f);
    assert(HalfToFloat(0x0001) > 0.0f && HalfToFloat(0x0001) < 1e-7f);
    assert(!std::isfinite(HalfToFloat(0x7c00)) && !std::isfinite(HalfToFloat(0x7e00)));
    // Tracker phases: menus after the copy are not "over the frame".
    {
        Tracker t2;
        t2.Draw(0x484cdbf5, 1, false, false);
        assert(t2.Draw(0x111, 1, false, true) && t2.last_over_frame);
        assert(t2.Draw(0x222, 1, false, false) && !t2.last_over_frame);
        t2.Draw(0x749bbec9, 3, true, false);
        assert(t2.Draw(0x444, 3, true, true) && !t2.last_over_frame);
    }
    // Wide mode's three passes at 32:9 (5120x1440, k = 0.5), screen edges: left third at the left
    // edge, middle third centred, right third at the right edge.
    {
        const auto p = Split(0, 5120, 5120, 1440, 0.5f);
        assert(p[0].anchor == Anchor::Left && p[1].anchor == Anchor::Centre && p[2].anchor == Anchor::Right);
        assert(p[0].columns.x0 == 0 && near(float(p[0].columns.x1), 853.3f, 1.0f));
        assert(near(float(p[1].columns.x0), 1280 + 853.3f, 1.0f) && near(float(p[1].columns.x1), 1280 + 1706.7f, 1.0f));
        assert(near(float(p[2].columns.x0), 5120 - 853.3f, 1.0f) && p[2].columns.x1 == 5120);
        // A game scissor on the left sixth is kept only in the left pass.
        const auto q = Split(0, 800, 5120, 1440, 0.5f);
        assert(q[0].columns.x1 > q[0].columns.x0 && q[1].columns.x1 == q[1].columns.x0 && q[2].columns.x1 == q[2].columns.x0);
        // A 21:9 area (3360 wide): the edges are at 880 and 4240.
        const auto r = Split(0, 5120, 5120, 1440, 0.5f, 7.0f / 3.0f);
        assert(r[0].columns.x0 == 880 && near(float(r[0].columns.x1), 880 + 853.3f, 1.0f));
        assert(r[2].columns.x1 == 4240 && near(float(r[2].columns.x0), 4240 - 853.3f, 1.0f));
        // 21:9 screen (3440x1440): k = 0.7757, area 0.
        const float k = Factor(16.0f / 9.0f, 3440, 1440);
        const auto u = Split(0, 3440, 3440, 1440, k);
        assert(u[0].columns.x0 == 0 && u[2].columns.x1 == 3440);
        assert(u[0].columns.x1 <= u[1].columns.x0 + 1 && u[1].columns.x1 <= u[2].columns.x0 + 1);
        assert(near(float(u[1].columns.x0 + u[1].columns.x1), 3440.0f, 2.0f)); // centred
    }
    std::puts("HUD layout: PASS (factor, viewport, scissor, settings, HUD draws, anchors, vertical, output aspect)");
}
