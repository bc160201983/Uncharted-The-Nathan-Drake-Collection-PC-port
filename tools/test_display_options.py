"""Launcher display rules: unified Upscaling + Anti-aliasing, DLSS 4.5 sharpening, latency row."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "launcher"))
import display_options as display  # noqa: E402


class UnifiedPickerTests(unittest.TestCase):
    def test_upscaling_choice_maps_existing_keys(self):
        cases = [
            ({"upscaler": "off", "fsr1": "0"}, "off"),
            ({"upscaler": "taa", "fsr1": "0"}, "off"),
            ({"upscaler": "off", "fsr1": "1"}, "fsr1"),
            ({"upscaler": "taa", "fsr1": "1"}, "fsr1"),
            ({"upscaler": "fsr3", "fsr1": "0"}, "fsr3"),
            ({"upscaler": "fsr4", "fsr1": "0"}, "fsr4"),
            ({"upscaler": "fsr411", "fsr1": "0"}, "fsr411"),
            ({"upscaler": "dlss", "fsr1": "0"}, "dlss"),
            ({"upscaler": "xess", "fsr1": "0"}, "xess"),
        ]
        for ini, expected in cases:
            with self.subTest(ini=ini):
                self.assertEqual(display.unified_choice(ini), expected)

    def test_anti_aliasing_is_off_taa_and_locked_with_temporal(self):
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "0"}), "taa")
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "1"}), "taa")
        for temporal in ("fsr3", "fsr4", "fsr411", "dlss", "xess"):
            ini = {"upscaler": temporal, "fsr1": "0"}
            self.assertEqual(display.anti_aliasing_choice(ini), "off")
            self.assertTrue(display.anti_aliasing_locked(ini))
        self.assertFalse(display.anti_aliasing_locked({"upscaler": "off", "fsr1": "0"}))
        self.assertFalse(display.anti_aliasing_locked({"upscaler": "taa", "fsr1": "1"}))

    def test_choice_transitions_preserve_or_clear_taa(self):
        # TAA only, then FSR 1 keeps TAA: FSR 1 + TAA.
        self.assertEqual(display.choice_updates("fsr1", taa=True),
                         {"upscaler": "taa", "fsr1": "1"})
        # FSR 1 + TAA, then Off keeps TAA: TAA-only.
        self.assertEqual(display.choice_updates("off", taa=True),
                         {"upscaler": "taa", "fsr1": "0"})
        # Temporal upscalers force TAA and FSR 1 off even if TAA was selected.
        for temporal in ("fsr3", "fsr4", "fsr411", "dlss", "xess"):
            self.assertEqual(display.choice_updates(temporal, taa=True),
                             {"upscaler": temporal, "fsr1": "0"})
        # Switching back from a temporal upscaler to Off/FSR 1 does not resurrect TAA.
        self.assertEqual(display.choice_updates("off", taa=False),
                         {"upscaler": "off", "fsr1": "0"})
        self.assertEqual(display.choice_updates("fsr1", taa=False),
                         {"upscaler": "off", "fsr1": "1"})
        # The Anti-aliasing picker only acts while no temporal upscaler is selected.
        self.assertEqual(display.anti_aliasing_updates({"upscaler": "off", "fsr1": "1"}, "taa"),
                         {"upscaler": "taa"})
        self.assertEqual(display.anti_aliasing_updates({"upscaler": "off", "fsr1": "1"}, "off"),
                         {"upscaler": "off"})
        self.assertEqual(display.anti_aliasing_updates({"upscaler": "fsr4", "fsr1": "0"}, "taa"), {})

    def test_legacy_temporal_fsr1_is_normalized(self):
        self.assertEqual(display.normalize_upscaling({"upscaler": "fsr3", "fsr1": "1"}), {"fsr1": "0"})
        self.assertEqual(display.normalize_upscaling({"upscaler": "dlss", "fsr1": "1"}), {"fsr1": "0"})
        self.assertEqual(display.normalize_upscaling({"upscaler": "xess", "fsr1": "1"}), {"fsr1": "0"})
        self.assertEqual(display.normalize_upscaling({"upscaler": "taa", "fsr1": "1"}), {})
        self.assertEqual(display.normalize_upscaling({"upscaler": "off", "fsr1": "1"}), {})

    def test_upscaling_activity(self):
        for choice in ("off",):
            self.assertFalse(display.upscaling_active(choice))
        for choice in ("fsr1", "fsr3", "fsr4", "fsr411", "dlss", "xess"):
            self.assertTrue(display.upscaling_active(choice))

    def test_quality_preset_maps_to_runtime_preset(self):
        for choice, value in (("off", "0"), ("quality", "1"), ("balanced", "2"),
                              ("performance", "3"), ("ultra", "4")):
            self.assertEqual(display.upscale_preset_value(choice), value)
        self.assertEqual(display.upscale_preset_value(None), "0")
        self.assertEqual(display.upscale_preset_value("unknown"), "0")
        for choice, value in (("off", "0"), ("quality", "1"), ("balanced", "2"),
                              ("performance", "3"), ("ultra", "4")):
            self.assertEqual(display.upscale_from_preset(value), choice)
        self.assertIsNone(display.upscale_from_preset("99"))
        self.assertIsNone(display.upscale_from_preset(None))


class AvailabilityTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def touch(self, relative):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x")

    def test_missing_components_are_not_offered(self):
        options = dict(display.upscaling_options(self.root))
        self.assertEqual(list(options), ["off", "fsr1", "fsr3", "xess"])
        self.assertNotIn("fsr4", options)
        self.assertNotIn("fsr411", options)
        self.assertNotIn("dlss", options)
        # XeSS is offered before its runtime DLL is downloaded so the launcher can fetch it;
        # it works on any Vulkan GPU libxess.dll supports, not just Intel.
        self.assertIn("xess", options)

    def test_options_detected_from_installed_files(self):
        self.touch("gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv")
        self.touch("gow3_pc/fsr4_411/t1080_m0/initializer.bin")
        self.touch("gow3_pc/out/gow3_dlss.dll")
        self.touch("gow3_pc/out/libxess.dll")
        options = dict(display.upscaling_options(self.root))
        self.assertEqual(list(options), ["off", "fsr1", "fsr3", "fsr4", "fsr411", "dlss", "xess"])


class DlssSharpeningTests(unittest.TestCase):
    def test_dlss45_detection(self):
        self.assertTrue(display.is_dlss45((310, 9, 16, 0)))
        self.assertTrue(display.is_dlss45((310, 1, 0)))
        self.assertFalse(display.is_dlss45((3, 7, 20, 0)))
        self.assertFalse(display.is_dlss45(None))
        self.assertFalse(display.is_dlss45(()))

    def test_installed_version_reads_runtime_dll(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self.assertIsNone(display.installed_dlss_version(root, read_version=lambda p: (310, 9, 16, 0)))
            path = root / "gow3_pc/out/nvngx_dlss.dll"
            path.parent.mkdir(parents=True)
            path.write_bytes(b"MZ")
            with mock.patch.object(display, "installed_dlss_version",
                                   wraps=display.installed_dlss_version):
                self.assertEqual(display.installed_dlss_version(
                    root, read_version=lambda p: (310, 9, 16, 0)), (310, 9, 16, 0))

    def test_aa_sharpening_zero_for_dlss45_only(self):
        for sharpen in (True, False):
            self.assertEqual(display.aa_sharpen_effective(sharpen, 0.3, "dlss", True), (False, 0.0))
        self.assertEqual(display.aa_sharpen_effective(True, 0.3, "dlss", False), (True, 0.3))
        self.assertEqual(display.aa_sharpen_effective(True, 0.3, "fsr4", True), (True, 0.3))
        self.assertEqual(display.aa_sharpen_effective(True, 0.3, "fsr3", True), (True, 0.3))
        self.assertEqual(display.aa_sharpen_effective(False, 0.3, "fsr4", False), (False, 0.0))
        self.assertEqual(display.aa_sharpen_effective(True, 5.0, "fsr4", False), (True, 2.0))
        self.assertEqual(display.aa_sharpen_effective(True, 0.3, "off", False), (False, 0.0))

    def test_rcas_zero_for_dlss45_only(self):
        self.assertEqual(display.rcas_effective(True, 75, "dlss", True), (False, 0))
        self.assertEqual(display.rcas_effective(True, 75, "dlss", False), (True, 75))
        self.assertEqual(display.rcas_effective(True, 75, "fsr4", True), (True, 75))
        self.assertEqual(display.rcas_effective(False, 75, "fsr4", False), (False, 0))
        self.assertEqual(display.rcas_effective(True, 250, "fsr4", False), (True, 100))


class LatencyTests(unittest.TestCase):
    def test_vendor_selection_and_single_row(self):
        self.assertEqual(display.gpu_vendor("NVIDIA GeForce RTX 5080"), "nvidia")
        self.assertEqual(display.gpu_vendor("AMD Radeon RX 7900 XTX"), "amd")
        self.assertEqual(display.gpu_vendor("Intel(R) Arc(TM) A770 Graphics"), "intel")
        self.assertIsNone(display.gpu_vendor("Some GPU"))
        self.assertEqual(display.latency_choice("NVIDIA GeForce RTX 5080")["key"], "reflex")
        self.assertEqual(display.latency_choice("NVIDIA GeForce RTX 5080")["label"], "NVIDIA Reflex")
        self.assertEqual(display.latency_choice("AMD Radeon RX 7900 XTX")["key"], "anti_lag")
        self.assertEqual(display.latency_choice("AMD Radeon RX 7900 XTX")["label"], "AMD Anti-Lag")
        # Intel XeLL is not offered: no latency row for Intel GPUs.
        self.assertIsNone(display.latency_choice("Intel Arc A770"))
        self.assertIsNone(display.latency_choice("Intel Arc A770", ("reflex", "anti_lag", "xell")))
        self.assertIsNone(display.latency_choice("Unknown GPU"))

    def test_frame_generation_legacy_xess_becomes_off(self):
        for value in ("3", "xess", "xefg", "bogus", ""):
            ini = {"frame_gen": value}
            with self.subTest(value=value):
                self.assertEqual(display.frame_gen_choice(ini), "0")
                self.assertFalse(display.frame_gen_selected(ini))
                self.assertFalse(display.reflex_locked(ini))
                self.assertEqual(display.normalize_frame_generation(ini), {"frame_gen": "0"})
        for value in ("1", "2"):
            ini = {"frame_gen": value}
            with self.subTest(value=value):
                self.assertEqual(display.frame_gen_choice(ini), value)
                self.assertTrue(display.frame_gen_selected(ini))
                self.assertTrue(display.reflex_locked(ini))
                self.assertEqual(display.normalize_frame_generation(ini), {})
        self.assertFalse(display.frame_gen_selected({"frame_gen": "0"}))
        self.assertFalse(display.reflex_locked({"frame_gen": "0"}))
        self.assertTrue(display.frame_gen_selected({"frame_gen": "dlss"}))
        self.assertEqual(display.frame_gen_choice({"frame_gen": "dlss"}), "1")
        self.assertEqual(display.frame_gen_choice({"frame_gen": "fsr3"}), "2")
        self.assertEqual(display.normalize_frame_generation({"frame_gen": "dlss"}), {"frame_gen": "1"})
        self.assertEqual(display.normalize_frame_generation({"frame_gen": "fsr3"}), {"frame_gen": "2"})


if __name__ == "__main__":
    unittest.main()
