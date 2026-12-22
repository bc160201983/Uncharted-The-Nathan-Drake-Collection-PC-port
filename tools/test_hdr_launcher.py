"""The launcher's HDR at the game's own size (probe_uncharted.native_hdr_composite)."""
import importlib.machinery
import importlib.util
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

from probe_uncharted import native_hdr_composite

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
_loader = importlib.machinery.SourceFileLoader("uncharted_launcher_hdr_tests",
                                               str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)

OPT_OUTS = {"UNCHARTED_TEMPORAL_AA": "1", "UNCHARTED_HDR_NATIVE": "1"}


class NativeHdrCompositeTests(unittest.TestCase):
    def run_it(self, env, game="u2", hdr_on=True, **environ):
        with mock.patch.dict(os.environ, {**OPT_OUTS, **environ}):
            return native_hdr_composite(env, game, (1920, 1080), hdr_on)

    def test_all_three_games_take_the_1_to_1_path(self):
        for game in ("u1", "u2", "u3"):
            env = {}
            self.assertTrue(self.run_it(env, game))
            self.assertEqual(env["GOW3_RENDER_RES"], "1920x1080")
            self.assertEqual(env["GOW3_OUTPUT_RES"], "1920x1080")
            self.assertEqual(env["GOW3_COMPOSITE_NATIVE"], "1")
            self.assertEqual(env["GOW3_UI_COMPOSITE_PS"], "749bbec9")
            self.assertEqual(env["GOW3_UI_TONEMAP_PS"], "484cdbf5")

    def test_lists_only_the_variables_it_set(self):
        # The renderer removes the listed ones without HDR output (vk_swapchain.cpp): a value the
        # player set must survive that.
        env = {"GOW3_UI_TONEMAP_PS": "12345678"}
        self.assertTrue(self.run_it(env))
        self.assertEqual(env["GOW3_UI_TONEMAP_PS"], "12345678")
        self.assertEqual(env["GOW3_COMPOSITE_NATIVE_ENV"].split(","),
                         ["GOW3_RENDER_RES", "GOW3_OUTPUT_RES", "GOW3_UI_COMPOSITE_PS"])
        # A GOW3_OUTPUT_RES already chosen by the live scene-preset path is kept on fallback.
        env = {"GOW3_UI_TONEMAP_PS": "12345678", "GOW3_OUTPUT_RES": "1920x1080"}
        self.assertTrue(self.run_it(env))
        self.assertEqual(env["GOW3_OUTPUT_RES"], "1920x1080")
        self.assertEqual(env["GOW3_COMPOSITE_NATIVE_ENV"].split(","),
                         ["GOW3_RENDER_RES", "GOW3_UI_COMPOSITE_PS"])

    def test_not_taken(self):
        cases = [
            ({"GOW3_RENDER_RES": "1280x720"}, {}),  # upscaling already chosen
            ({}, {"game": "other"}),
            ({}, {"UNCHARTED_HDR_NATIVE": "0"}),
            ({}, {"UNCHARTED_TEMPORAL_AA": "0"}),
        ]
        for env, options in cases:
            before = dict(env)
            with self.subTest(env=env, options=options):
                self.assertFalse(self.run_it(env, **options))
                self.assertEqual(env, before)

    def test_sdr_launch_advertises_live_native_hdr_capability(self):
        # A launch that starts with HDR off can turn HDR on in the game without a restart: the
        # probe marks the native-composite HDR session and its shaders, while the SDR render
        # size/composite flags stay absent so the SDR path is unchanged until HDR is enabled.
        env = {}
        self.assertFalse(self.run_it(env, hdr_on=False))
        self.assertEqual(env["GOW3_HDR_NATIVE_CAPABLE"], "1")
        self.assertEqual(env["GOW3_UI_COMPOSITE_PS"], "749bbec9")
        self.assertEqual(env["GOW3_UI_TONEMAP_PS"], "484cdbf5")
        self.assertNotIn("GOW3_COMPOSITE_NATIVE", env)
        self.assertNotIn("GOW3_RENDER_RES", env)
        self.assertNotIn("GOW3_OUTPUT_RES", env)
        # The opt-out env still suppresses the live-capable marker.
        env = {}
        with mock.patch.dict(os.environ, {"UNCHARTED_HDR_NATIVE": "0"}):
            self.assertFalse(native_hdr_composite(env, "u2", (1920, 1080), False))
        self.assertEqual(env, {})


class LiveHdrLaunchSizesTests(unittest.TestCase):
    def test_temporal_hdr_keeps_the_guest_output_size_for_live_presets(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "ultra"}
        for upscaling in ("fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess"):
            for hdr_on in (False, True):
                self.assertEqual(launcher.game_launch_sizes(settings, upscaling, hdr_on),
                                 ("2560x1600", "2560x1600"))
        # Off/FSR 1/TAA under HDR keep the fixed composite layout and its launch preset.
        off = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "off"}
        self.assertEqual(launcher.game_launch_sizes(off, "off", True), ("2560x1600", None))


class HdrHelpTests(unittest.TestCase):
    def test_launcher_hdr_help_describes_live_toggle(self):
        source = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        start = source.index('self.ini_toggle(page, "hdr", "HDR10 output"')
        block = source[start:start + 600]
        self.assertIn("live", block)
        self.assertIn("in-game", block)
        self.assertNotIn("applies after a restart", block)

    def test_overlay_help_does_not_require_restart(self):
        overlay = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_overlay.cpp").read_text(
            encoding="utf-8")
        self.assertNotIn("Restart after enabling HDR", overlay)
        self.assertIn("applied live", overlay)


if __name__ == "__main__":
    unittest.main()
