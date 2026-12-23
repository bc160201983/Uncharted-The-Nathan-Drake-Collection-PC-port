"""Launch-size and live scene-preset env rules shared by the launcher and probe."""
import importlib.machinery
import importlib.util
import os
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))
import display_options as display  # noqa: E402
import probe_uncharted as probe  # noqa: E402

_loader = importlib.machinery.SourceFileLoader(
    "uncharted_launcher_live_preset_tests",
    str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)


class LauncherLaunchSizeTests(unittest.TestCase):
    def test_sdr_non_scaled_launches_still_pass_the_native_output_size(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "off"}
        for upscaling in ("off", "fsr1"):
            with self.subTest(upscaling=upscaling):
                self.assertEqual(launcher.game_launch_sizes(settings, upscaling),
                                 ("2560x1600", "2560x1600"))
        self.assertEqual(launcher.TEMPORAL_UPSCALERS, display.TEMPORAL_UPSCALERS)

    def test_temporal_upscalers_keep_native_sizes_for_sdr_and_hdr(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "ultra"}
        for upscaling in ("fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess"):
            for hdr_on in (False, True):
                with self.subTest(upscaling=upscaling, hdr_on=hdr_on):
                    self.assertEqual(launcher.game_launch_sizes(settings, upscaling, hdr_on),
                                     ("2560x1600", "2560x1600"))

    def test_hdr_non_scaled_keeps_the_existing_fixed_layout(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "off"}
        self.assertEqual(launcher.game_launch_sizes(settings, "off", True), ("2560x1600", None))

    def test_scaled_fsr1_forwards_its_render_and_output_size(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "quality"}
        render, output = launcher.game_launch_sizes(settings, "fsr1")
        self.assertEqual(output, "2560x1600")
        self.assertNotEqual(render, output)

    def test_off_and_taa_use_live_scaling_without_fixed_render_size(self):
        settings = {"resolution": "2560x1600", "aspect": "16:10", "upscale": "quality"}
        for upscaling in ("off", "taa"):
            for hdr_on in (False, True):
                with self.subTest(upscaling=upscaling, hdr_on=hdr_on):
                    self.assertEqual(launcher.game_launch_sizes(settings, upscaling, hdr_on),
                                     ("2560x1600", "2560x1600"))


class ProbeLivePresetEnvTests(unittest.TestCase):
    def test_live_env_set_when_no_upscaler_was_active_at_launch(self):
        env = {}
        probe.apply_upscaling_launch_env(env, (2560, 1600), "", 2560, 1600)
        self.assertEqual(env["GOW3_OUTPUT_RES"], "2560x1600")
        self.assertNotIn("GOW3_RENDER_RES", env)
        self.assertNotIn("GOW3_UI_COMPOSITE_PS", env)

    def test_live_env_set_when_output_equals_render_size(self):
        env = {}
        probe.apply_upscaling_launch_env(env, (2560, 1600), "2560x1600", 2560, 1600)
        self.assertEqual(env["GOW3_OUTPUT_RES"], "2560x1600")
        self.assertNotIn("GOW3_RENDER_RES", env)

    def test_scaled_launch_keeps_the_fixed_composite_path(self):
        env = {}
        probe.apply_upscaling_launch_env(env, (1712, 1068), "2560x1600", 2560, 1600)
        self.assertEqual(env["GOW3_RENDER_RES"], "1712x1068")
        self.assertEqual(env["GOW3_OUTPUT_RES"], "2560x1600")
        self.assertEqual(env["GOW3_UI_COMPOSITE_PS"], "749bbec9")
        self.assertEqual(env["GOW3_UI_TONEMAP_PS"], "484cdbf5")

    def test_drakes_fortune_fallback_keeps_fsr1_and_composite_path(self):
        env = {}
        probe.apply_upscaling_launch_env(env, (2880, 1620), "", 3840, 2160)
        self.assertEqual(env["GOW3_FSR1"], "1")
        self.assertEqual(env["GOW3_RENDER_RES"], "2880x1620")
        self.assertEqual(env["GOW3_OUTPUT_RES"], "3840x2160")

    def test_temporal_aa_disabled_does_not_set_runtime_sizes(self):
        env = {"UNCHARTED_TEMPORAL_AA": "0"}
        probe.apply_upscaling_launch_env(env, (2560, 1600), "2560x1600", 2560, 1600)
        self.assertNotIn("GOW3_OUTPUT_RES", env)
        self.assertNotIn("GOW3_RENDER_RES", env)

    def test_hdr_live_preset_keeps_the_native_output_for_native_composite(self):
        env = {}
        with mock.patch.dict(os.environ, {"UNCHARTED_TEMPORAL_AA": "1",
                                          "UNCHARTED_HDR_NATIVE": "1"}):
            probe.apply_upscaling_launch_env(env, (2560, 1600), "2560x1600", 2560, 1600)
            self.assertTrue(probe.native_hdr_composite(env, "u2", (2560, 1600), True))
        self.assertEqual(env["GOW3_OUTPUT_RES"], "2560x1600")
        self.assertEqual(env["GOW3_RENDER_RES"], "2560x1600")
        self.assertEqual(env["GOW3_COMPOSITE_NATIVE"], "1")


if __name__ == "__main__":
    unittest.main()
