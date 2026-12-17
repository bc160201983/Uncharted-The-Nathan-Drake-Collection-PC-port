"""Launcher display rules: unified Upscaling + Anti-aliasing and DLSS 4.5 sharpening."""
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
        ]
        for ini, expected in cases:
            with self.subTest(ini=ini):
                self.assertEqual(display.unified_choice(ini), expected)

    def test_anti_aliasing_is_off_taa_and_locked_with_temporal(self):
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "0"}), "taa")
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "1"}), "taa")
        for temporal in ("fsr3", "fsr4", "fsr411", "dlss"):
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
        for temporal in ("fsr3", "fsr4", "fsr411", "dlss"):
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
        self.assertEqual(display.normalize_upscaling({"upscaler": "taa", "fsr1": "1"}), {})
        self.assertEqual(display.normalize_upscaling({"upscaler": "off", "fsr1": "1"}), {})

    def test_upscaling_activity_and_shape(self):
        self.assertFalse(display.upscaling_active("off"))
        for choice in ("fsr1", "fsr3", "fsr4", "fsr411", "dlss"):
            self.assertTrue(display.upscaling_active(choice))
        self.assertTrue(display.upscaling_temporal("fsr411"))
        self.assertFalse(display.upscaling_temporal("fsr1"))
        self.assertTrue(display.fsr1_only("fsr1"))
        self.assertFalse(display.fsr1_only("fsr4"))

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
        self.assertEqual(list(options), ["off", "fsr1", "fsr3"])
        self.assertNotIn("fsr4", options)
        self.assertNotIn("fsr411", options)
        self.assertNotIn("dlss", options)

    def test_options_detected_from_installed_files(self):
        self.touch("gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv")
        self.touch("gow3_pc/fsr4_411/t1080_m0/initializer.bin")
        self.touch("gow3_pc/out/gow3_dlss.dll")
        # The DLL updater is not part of this build: DLSS also needs NVIDIA's nvngx_dlss.dll.
        self.assertNotIn("dlss", dict(display.upscaling_options(self.root)))
        self.touch("gow3_pc/out/nvngx_dlss.dll")
        options = dict(display.upscaling_options(self.root))
        self.assertEqual(list(options), ["off", "fsr1", "fsr3", "fsr4", "fsr411", "dlss"])


class DlssSharpeningTests(unittest.TestCase):
    def test_dlss45_detection(self):
        self.assertTrue(display.is_dlss45((310, 9, 16, 0)))
        self.assertTrue(display.is_dlss45((310, 1, 0)))
        self.assertTrue(display.is_dlss45("310.9.16.0"))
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


if __name__ == "__main__":
    unittest.main()
