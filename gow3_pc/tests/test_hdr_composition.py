"""HDR composition invariants: scene brightness survives UI-white rebasing and PQ encoding."""
import math
from pathlib import Path
import unittest


def encode(v):
    a = abs(v)
    return math.copysign(12.92*a if a < 0.0031308 else 1.055*a**(1/2.4)-0.055, v)


def decode(v):
    a = abs(v)
    return math.copysign(a/12.92 if a <= 0.04045 else ((a+0.055)/1.055)**2.4, v)


def display_gamma(linear, gamma):
    """The presentation shader's gamma() transfer (PS4 DCE math; gamma scales the sRGB exponent)."""
    cutoff = 0.0031308
    exponent = min(max(gamma, 0.1), 2.0) / 2.4
    if exponent >= 1.0:
        offset = (exponent - 1.0) * cutoff
        y0 = ((cutoff + offset) / (offset + 1.0)) ** exponent
    else:
        offset = 1.0 / (1.0 / ((1.0 - exponent) * cutoff**exponent) - 1.0)
        y0 = (offset + 1.0) * cutoff**exponent - offset
    x = max(linear, 0.0)
    if x < cutoff:
        return y0 / cutoff * x
    if exponent >= 1.0:
        return ((x + offset) / (offset + 1.0)) ** exponent
    return (offset + 1.0) * x**exponent - offset


def old_display_gamma(linear, gamma):
    """The replaced additive mapping 1 / (2.4 + 1.0 - gamma), kept to quantify the regression."""
    cutoff, a, b, d = 0.0031308, 1.055, 0.055, 12.92
    exponent = 1.0 / (2.4 + 1.0 - gamma)
    if gamma > 1.0:
        tangent = (b / (a * (1.0 - exponent))) ** (1.0 / exponent)
        slope = a * exponent * tangent ** (exponent - 1.0)
        return slope * linear if linear < tangent else a * linear**exponent - b
    slope = d if gamma == 1.0 else (a * cutoff**exponent - b) / cutoff
    return slope * linear if linear < cutoff else a * linear**exponent - b


def pq(nits):
    """SMPTE ST 2084 inverse EOTF (nits -> PQ signal)."""
    m1, m2 = 0.1593017578125, 78.84375
    c1, c2, c3 = 0.8359375, 18.8515625, 18.6875
    y = min(max(nits, 0.0) / 10000.0, 1.0) ** m1
    return ((c1 + c2*y) / (1.0 + c3*y)) ** m2


BT709_TO_BT2020 = (
    (0.6274040, 0.3292820, 0.0433136),
    (0.0690970, 0.9195400, 0.0113612),
    (0.0163916, 0.0880132, 0.8955950),
)


def bt2446a_inverse(color, sdr_nits, target_nits):
    """Renodx::tonemap::inverse::bt2446a::BT2020: Rec.2020 linear in/out (nits)."""
    inverse_gamma = 2.4
    gamma = 1.0 / inverse_gamma
    luma = (0.2627002120, 0.6779980715, 0.0593017165)
    color = [max(c, 0.0) ** gamma for c in color]
    y_tmo = sum(a * b for a, b in zip(color, luma))
    chromas_bt2020 = [2.0 - 2.0 * y for y in luma]
    chromas_sdr = [(c - y_tmo) / k for c, k in zip(color, chromas_bt2020)]
    y_sdr = y_tmo + max(0.1 * chromas_sdr[0], 0.0)
    p_sdr = 1.0 + 32.0 * (sdr_nits / 10000.0) ** gamma
    y_c = math.log(y_sdr * (p_sdr - 1.0) + 1.0) / math.log(p_sdr)
    y_p_0 = y_c / 1.0770
    y_p_2 = (y_c - 0.5000) / 0.5000
    y_p_1 = (-2.7811 + math.sqrt(max(4.83307641 - 4.604 * y_c, 0.0))) / -2.302
    if y_p_0 <= 0.7399:
        y_p = y_p_0
    elif 0.7399 < y_p_1 < 0.9909:
        y_p = y_p_1
    elif y_p_2 >= 0.9909:
        y_p = y_p_2
    else:
        y_p = y_p_1
    p_hdr = 1.0 + 32.0 * (target_nits / 10000.0) ** gamma
    y_ = (p_hdr ** y_p - 1.0) / (p_hdr - 1.0)
    col_scale = y_sdr / (1.1 * y_) if y_ > 0.0 else 1.0
    out = [(cb * cs) / col_scale + y_ for cb, cs in zip(chromas_bt2020, chromas_sdr)]
    out = [min(max(c, 0.0), 1.0) ** inverse_gamma * target_nits for c in out]
    return out


def movie_autohdr_nits(stored, video_nits, peak_nits):
    """The shader's Hdr10MovieFromStored before PQ: stored sRGB -> Rec.2020 nits."""
    peak = max(peak_nits, 1.0)
    target = min(max(video_nits, 1.0), peak)
    linear709 = [decode(min(max(c, 0.0), 1.0)) for c in stored]
    linear2020 = [sum(BT709_TO_BT2020[r][c] * linear709[c] for c in range(3))
                  for r in range(3)]
    nits = bt2446a_inverse(linear2020, 100.0, target)
    return [min(max(c, 0.0), peak) for c in nits]


class CompositionTests(unittest.TestCase):
    def test_scene_luminance_survives_ui_white_changes(self):
        for game in (48, 80, 194, 203, 500):
            for ui in (48, 80, 196, 203, 500):
                for scene in (0, 0.0001, 0.002, 0.18, 1, 4, 20):
                    # Scene is linear, rebased from game white to UI white, stored sRGB,
                    # decoded at presentation and multiplied by UI white.
                    rebased = scene * game / ui
                    stored = encode(rebased)
                    presented = decode(stored) * ui
                    self.assertAlmostEqual(scene * game, presented,
                                           delta=max(1e-9, scene * game * 1e-9))

    def test_opaque_ui_white_tracks_ui_nits(self):
        for ui in (48, 80, 196, 203, 500):
            self.assertAlmostEqual(decode(encode(1.0)) * ui, ui, places=10)

    def test_transparent_ui_blends_in_linear_light(self):
        game, ui, scene = 194, 500, 0.18
        for alpha in (0.0, 0.25, 0.5, 0.75, 1.0):
            rebased = scene * game / ui
            blended = alpha * 1.0 + (1.0 - alpha) * rebased
            presented = decode(encode(blended)) * ui
            expected = (alpha * 1.0 + (1.0 - alpha) * scene * game / ui) * ui
            self.assertAlmostEqual(expected, presented, places=9)

    def test_pq_reference_white_and_peak(self):
        # ITU-R BT.2408 reference white and common HDR10 peak values.
        self.assertAlmostEqual(pq(100.0), 0.5080784215, places=8)
        self.assertAlmostEqual(pq(203.0), 0.5806888810, places=8)
        self.assertAlmostEqual(pq(1000.0), 0.7518270965, places=8)

    def test_srgb_view_draw_into_float_display_stores_encoded_values(self):
        # The HDR10 display buffer stores sRGB-encoded values that presentation decodes and
        # scales by UI white. A guest sRGB render target (menu 3D model) encodes the shader's
        # linear output on write. The float image has no sRGB view, so the chain decodes the
        # display buffer to linear, draws, and encodes back; the displayed luminance must be
        # the shader's linear value times UI white. Storing the linear value unchanged and
        # letting presentation decode it again (the former bug) would be ~10x too dark.
        ui = 203.0
        linear = 0.1
        stored = encode(linear)
        self.assertAlmostEqual(decode(stored) * ui, linear * ui, places=9)
        self.assertLess(decode(linear) * ui, 0.25 * linear * ui)
        # Alpha-blended sRGB draw over a UNORM-drawn (already encoded) background: the draw
        # blends in linear light with the decoded destination and the result is encoded.
        background = 0.35  # stored sRGB value written through a UNORM view
        alpha = 0.5
        blended = alpha * linear + (1.0 - alpha) * decode(background)
        presented = decode(encode(blended)) * ui
        self.assertAlmostEqual(presented, blended * ui, places=9)

    def test_unorm_view_draw_keeps_its_stored_values(self):
        # The UI's UNORM-view draws write already sRGB-encoded values to the float display
        # buffer; decode->encode around an sRGB-view batch must leave them unchanged.
        ui = 203.0
        for stored in (0.0, 0.02, 0.5, 1.0):
            roundtrip = encode(decode(stored))
            self.assertAlmostEqual(roundtrip, stored, places=9)
            self.assertAlmostEqual(decode(roundtrip) * ui, decode(stored) * ui, places=9)

    def test_peak_clamps_bright_ui_output(self):
        peak = 1000.0

        def encode_pq(linear, white_nits):
            nits = min(linear * white_nits, peak)
            return pq(nits)

        self.assertAlmostEqual(encode_pq(1.0, 500.0), pq(500.0), places=10)
        self.assertAlmostEqual(encode_pq(4.0, 500.0), pq(1000.0), places=10)
        self.assertLessEqual(encode_pq(100.0, 500.0), pq(peak) + 1e-15)

    def test_sdr_post_process_keeps_the_hdr_path_out(self):
        # The SDR presentation pipeline must stay the pre-HDR shader: the HDR10 branches and
        # helpers live only in post_process.frag, used by the lazily built HDR pipeline.
        shaders = Path(__file__).resolve().parent.parent / 'gpu/shadps4/video_core/host_shaders'
        sdr = (shaders / 'post_process_sdr.frag').read_text()
        hdr = (shaders / 'post_process.frag').read_text()
        common = (shaders / 'hdr_common.glsl').read_text()
        self.assertNotIn('hdr_common.glsl', sdr)
        self.assertNotIn('Hdr10FromLinear', sdr)
        self.assertNotIn('Hdr10MovieFromStored', sdr)
        self.assertIn('Hdr10FromLinear', hdr)
        self.assertIn('Hdr10MovieFromStored', hdr)
        self.assertIn('Bt2446aInverse', common)

    def test_sdr_display_gamma_toe_meets_the_curve(self):
        # Regression: post_process_sdr.frag kept the old d * rgb / gamma toe after the HDR shader
        # was fixed. At low gamma the toe rose above the curve and dark colours jumped.
        cutoff = 0.0031308
        for gamma in (0.1, 0.5, 0.8, 1.0, 1.2, 1.5, 2.0):
            below = display_gamma(cutoff * 0.999, gamma)
            above = display_gamma(cutoff * 1.001, gamma)
            self.assertAlmostEqual(below, above, delta=0.001)
            # The power segment and the linear toe also meet with the same slope (C1).
            epsilon = cutoff * 1e-3
            toe_slope = (display_gamma(cutoff, gamma) -
                         display_gamma(cutoff - epsilon, gamma)) / epsilon
            curve_slope = (display_gamma(cutoff + epsilon, gamma) -
                           display_gamma(cutoff, gamma)) / epsilon
            self.assertAlmostEqual(toe_slope, curve_slope, delta=max(0.01, curve_slope * 2e-3))
        # At unit gamma the DCE curve is essentially the sRGB transfer (the hardware-derived
        # continuity offset is 0.0556 rather than 0.055, so the dark toe is slightly different).
        self.assertEqual(display_gamma(0.0, 1.0), 0.0)
        self.assertAlmostEqual(display_gamma(1.0, 1.0), 1.0, places=6)
        for linear in (0.0001, cutoff, 0.01, 0.18, 0.5):
            self.assertAlmostEqual(display_gamma(linear, 1.0), encode(linear), delta=0.001)
        # The old toe at gamma 0.1 was ~3x brighter than the curve at the cutoff.
        old_toe = 12.92 * cutoff / 0.1
        self.assertGreater(old_toe, display_gamma(cutoff, 0.1) * 2.0)
        shaders = Path(__file__).resolve().parent.parent / 'gpu/shadps4/video_core/host_shaders'
        for name in ('post_process_sdr.frag', 'post_process.frag'):
            shader = (shaders / name).read_text()
            self.assertIn('float g = clamp(pp.gamma, 0.1, 2.0);', shader)
            self.assertIn('return display_transfer(g / 2.4, cutoff, rgb);', shader)
            self.assertNotIn('2.4 + 1.0 - pp.gamma', shader)
            self.assertNotIn('d * rgb / pp.gamma', shader)
            self.assertNotIn('if (pp.gamma > 1.0)', shader)
        # The old fixed-cutoff formula went negative / non-monotonic around gamma > 1; the DCE
        # transfer stays non-negative, continuous and increasing over the whole valid range.
        for gamma in (0.1, 0.5, 0.8, 1.0, 1.2, 1.5, 2.0):
            previous = -1.0
            for linear in (0.0, 0.0001, 0.001, 0.003, 0.005, 0.01, 0.02, 0.03, 0.05, 0.1, 0.18, 1.0):
                value = display_gamma(linear, gamma)
                self.assertGreaterEqual(value, 0.0)
                self.assertGreaterEqual(value, previous)
                previous = value

    def test_u3_brightness_slider_uses_the_full_dce_gamma_slope(self):
        # Uncharted 3 computes gamma = 0.8 + 0.004 * (100 - brightness) at its
        # sceVideoOutColorSettingsSetGamma call sites: slider 0 passes 1.2, 50 passes 1.0 and
        # 100 passes 0.8. The replaced additive formula moved the output exponent by only
        # +/-0.035 over the whole slider; scaling the sRGB exponent by gamma moves it +/-0.083.
        def slider_gamma(slider):
            return 0.8 + 0.004 * (100 - slider)

        self.assertAlmostEqual(slider_gamma(0), 1.2, places=6)
        self.assertAlmostEqual(slider_gamma(50), 1.0, places=6)
        self.assertAlmostEqual(slider_gamma(100), 0.8, places=6)
        for linear in (0.05, 0.1, 0.18, 0.5):
            darkest = display_gamma(linear, slider_gamma(0))
            default = display_gamma(linear, slider_gamma(50))
            brightest = display_gamma(linear, slider_gamma(100))
            self.assertLess(darkest, default)
            self.assertLess(default, brightest)
            old_swing = (old_display_gamma(linear, slider_gamma(100)) -
                         old_display_gamma(linear, slider_gamma(0)))
            self.assertGreater(brightest - darkest, 1.5 * old_swing)
        # The default slider position is gamma 1.0, which matches sRGB closely.
        self.assertAlmostEqual(display_gamma(0.18, slider_gamma(50)), encode(0.18), delta=0.001)
        # The shader clamps the game value to the documented range.
        self.assertEqual(display_gamma(0.18, 0.0), display_gamma(0.18, 0.1))
        self.assertEqual(display_gamma(0.18, 5.0), display_gamma(0.18, 2.0))

    def test_movie_autohdr_is_bt2446a_inverse_with_video_peak(self):
        # RenoDX's SDR-video AutoHDR (UpscaleVideoPass / BT.2446a inverse): black stays black,
        # SDR white maps to Video Brightness (500 nits, capped at Peak brightness), and the curve
        # is monotonic in between rather than a flat SDR expansion at paper white.
        for peak, video in ((1000.0, 500.0), (1000.0, 1000.0), (400.0, 500.0), (1000.0, 800.0)):
            target = min(video, peak)
            black = movie_autohdr_nits((0.0, 0.0, 0.0), video, peak)
            self.assertEqual(black, [0.0, 0.0, 0.0])
            white = movie_autohdr_nits((1.0, 1.0, 1.0), video, peak)
            for channel in white:
                self.assertAlmostEqual(channel, target, delta=max(1e-3, target * 1e-5))
            levels = [0.0, 0.05, 0.1, 0.25, 0.5, 0.75, 0.9, 1.0]
            values = [movie_autohdr_nits((v, v, v), video, peak)[0] for v in levels]
            self.assertEqual(values, sorted(values))
            for v in values:
                self.assertLessEqual(v, peak + 1e-6)
            # Mid-grey code 0.5 (BT.1886 -> 0.5^2.4 = 0.189 linear SDR) stays well below white.
            mid = movie_autohdr_nits((0.5, 0.5, 0.5), video, peak)[0]
            self.assertGreater(mid, 20.0)
            self.assertLess(mid, target * 0.25)

    def test_movie_autohdr_matches_renodx_video_response(self):
        # Values from RenoDX draw::UpscaleVideoPass at paper white 203 and UI white 203, with
        # the display buffer's stored sRGB values decoded with the sRGB transfer:
        # SDR code 0.5 -> ~55 nits and code 1.0 -> video brightness (500 nits). The direct
        # BT.2446a curve with target = Video Brightness matches those values.
        for code, expected in ((0.0, 0.0), (0.5, 55.3), (0.75, 158.1), (1.0, 500.0)):
            nits = movie_autohdr_nits((code, code, code), 500.0, 1000.0)[0]
            self.assertAlmostEqual(nits, expected, delta=max(0.5, expected * 0.02))

    def test_movie_autohdr_converts_primaries_to_rec2020(self):
        # A saturated BT.709 color is converted to BT.2020 before the inverse tone map; a
        # neutral input stays neutral (equal R/G/B) and colors keep their hue direction.
        grey = movie_autohdr_nits((0.5, 0.5, 0.5), 500.0, 1000.0)
        self.assertAlmostEqual(grey[0], grey[1], delta=0.001)
        self.assertAlmostEqual(grey[1], grey[2], delta=0.001)
        red = movie_autohdr_nits((1.0, 0.0, 0.0), 500.0, 1000.0)
        self.assertGreater(red[0], red[1])
        self.assertGreater(red[0], red[2])
        self.assertGreaterEqual(min(red), 0.0)


if __name__ == '__main__':
    unittest.main()
