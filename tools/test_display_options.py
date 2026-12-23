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
            ({"upscaler": "fsr4lite", "fsr1": "0"}, "fsr4lite"),
            ({"upscaler": "fsr4v07", "fsr1": "0"}, "fsr4v07"),
            ({"upscaler": "fsr411", "fsr1": "0"}, "fsr4"),  # removed replay migration
            ({"upscaler": "dlss", "fsr1": "0"}, "dlss"),
            ({"upscaler": "xess", "fsr1": "0"}, "xess"),
        ]
        for ini, expected in cases:
            with self.subTest(ini=ini):
                self.assertEqual(display.unified_choice(ini), expected)

    def test_anti_aliasing_is_off_taa_and_locked_with_temporal(self):
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "0"}), "taa")
        self.assertEqual(display.anti_aliasing_choice({"upscaler": "taa", "fsr1": "1"}), "taa")
        for temporal in ("fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess"):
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
        for temporal in ("fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess"):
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
        self.assertEqual(display.normalize_upscaling({"upscaler": "fsr411", "fsr1": "1"}),
                         {"upscaler": "fsr4", "fsr1": "0"})
        self.assertEqual(display.normalize_upscaling({"upscaler": "fsr411", "fsr1": "0"}),
                         {"upscaler": "fsr4"})

    def test_upscaling_activity(self):
        for choice in ("off",):
            self.assertFalse(display.upscaling_active(choice))
        for choice in ("fsr1", "fsr3", "fsr4", "fsr4lite", "fsr4v07", "dlss", "xess"):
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
        self.assertEqual(list(options), ["off", "fsr1", "taau", "fsr3", "xess"])
        self.assertNotIn("fsr4", options)
        self.assertNotIn("fsr4lite", options)
        self.assertNotIn("fsr4v07", options)
        self.assertNotIn("dlss", options)
        # XeSS is offered before its runtime DLL is downloaded so the launcher can fetch it;
        # it works on any Vulkan GPU libxess.dll supports, not just Intel.
        self.assertIn("xess", options)

    def test_options_detected_from_installed_files(self):
        self.touch("gow3_pc/out/amd_fidelityfx_upscaler_vk.dll")
        self.touch("gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv")
        self.touch("gow3_pc/out/gow3_dlss.dll")
        self.touch("gow3_pc/out/libxess.dll")
        self.touch("gow3_pc/out/dittosr_vk.dll")
        options = dict(display.upscaling_options(self.root))
        self.assertEqual(list(options),
                         ["off", "fsr1", "taau", "fsr3", "fsr4v07", "fsr4", "fsr4lite", "dlss", "xess",
                          "ditto"])
        self.assertEqual(options["fsr4"], "FSR 4.1.2")
        self.assertEqual(options["fsr4lite"], "FSR 4.1.2 Lite")
        self.assertEqual(options["fsr4v07"], "FSR 4.0 INT8 (unofficial)")
        self.assertEqual(options["ditto"], "DittoSR 0.7.1")

    def test_ditto_is_a_separate_temporal_provider(self):
        self.assertNotIn("ditto", dict(display.upscaling_options(self.root)))
        self.touch("gow3_pc/out/dittosr_vk.dll")
        options = display.upscaling_options(self.root)
        families = display.upscaling_family_options(options)
        self.assertEqual([value for value, _ in families],
                         ["off", "taau", "fsr", "xess", "ditto"])
        self.assertEqual(display.upscaling_family("ditto"), "ditto")
        self.assertEqual(display.upscaling_family("fsr4lite"), "fsr")
        self.assertNotIn("ditto", display.FSR_VERSION_CHOICES)
        self.assertEqual(display.unified_choice({"upscaler": "ditto", "fsr1": "1"}), "ditto")
        self.assertEqual(display.choice_updates("ditto", taa=True),
                         {"upscaler": "ditto", "fsr1": "0"})
        self.assertTrue(display.upscaling_active("ditto"))

    def test_dlss_and_xess_labels_use_runtime_versions(self):
        self.touch("gow3_pc/out/gow3_dlss.dll")
        self.touch("gow3_pc/out/nvngx_dlss.dll")
        self.touch("gow3_pc/out/libxess.dll")
        with mock.patch.object(display, "installed_dlss_version",
                               return_value=(310, 9, 16, 0)), \
                mock.patch.object(display, "xess_runtime_version", return_value="3.0.2"):
            options = dict(display.upscaling_options(self.root))
        self.assertEqual(options["dlss"], "DLSS 4.5 (310.9.16)")
        self.assertEqual(options["xess"], "XeSS 3.0.2")
        with mock.patch.object(display, "installed_dlss_version",
                               return_value=(3, 7, 20, 0)):
            self.assertEqual(display.dlss_label(self.root), "DLSS 3.7.20")
        with mock.patch.object(display, "installed_dlss_version", return_value=None):
            self.assertEqual(display.dlss_label(self.root), "DLSS")

    def test_xess_label_reads_downloaded_libxess_version(self):
        self.touch("gow3_pc/out/libxess-2.1.1.dll")  # side-by-side copies do not label the selector
        with mock.patch.object(display.dlls, "read_file_version", return_value=None):
            self.assertEqual(display.xess_label(self.root), "XeSS")
        self.touch("gow3_pc/out/libxess.dll")
        with mock.patch.object(display.dlls, "read_file_version",
                               return_value=(3, 0, 2, 0)):
            self.assertEqual(display.xess_label(self.root), "XeSS 3.0.2")

    def test_gpu_filtering_hides_unavailable_upscalers(self):
        self.touch("gow3_pc/out/amd_fidelityfx_upscaler_vk.dll")
        self.touch("gow3_pc/fsr4_shaders/fsr4_model_v07_i8_native_1080_pre.spv")
        self.touch("gow3_pc/out/gow3_dlss.dll")
        self.touch("gow3_pc/out/libxess.dll")
        amd_igpu = dict(display.upscaling_options(self.root, gpu_name="AMD Radeon(TM) 860M Graphics"))
        self.assertIn("fsr4lite", amd_igpu)
        self.assertNotIn("fsr4", amd_igpu)
        self.assertNotIn("dlss", amd_igpu)
        nvidia = dict(display.upscaling_options(self.root, gpu_name="NVIDIA GeForce RTX 5060 Laptop GPU"))
        self.assertIn("dlss", nvidia)
        self.assertIn("fsr4lite", nvidia)
        self.assertNotIn("fsr4", nvidia)
        rdna4 = dict(display.upscaling_options(self.root, gpu_name="AMD Radeon RX 9070 XT"))
        self.assertIn("fsr4", rdna4)
        self.assertIn("fsr4lite", rdna4)
        self.assertNotIn("dlss", rdna4)
        old = dict(display.upscaling_options(self.root, gpu_name="NVIDIA GeForce GTX 1660 SUPER"))
        self.assertNotIn("fsr4lite", old)
        self.assertNotIn("fsr4", old)
        self.assertNotIn("fsr4v07", old)
        self.assertNotIn("dlss", old)

    def test_frame_gen_options_follow_gpu(self):
        self.assertEqual([v for v, _ in display.frame_gen_options("AMD Radeon RX 9070 XT")],
                         ["0", "2", "4"])
        self.assertEqual([v for v, _ in display.frame_gen_options("NVIDIA GeForce RTX 5060")],
                         ["0", "1", "2"])
        self.assertEqual([v for v, _ in display.frame_gen_options("NVIDIA GeForce RTX 3060")],
                         ["0", "2"])
        self.assertEqual([v for v, _ in display.frame_gen_options("AMD Radeon(TM) 860M Graphics")],
                         ["0", "2"])
        self.assertEqual([v for v, _ in display.frame_gen_options(None)], ["0", "1", "2", "4"])

    def test_dlss_preset_options_and_normalization(self):
        labels = dict(display.DLSS_PRESET_OPTIONS)
        self.assertEqual(set(labels), {"default", "e", "f", "j", "k", "l", "m"})
        self.assertIn("Transformer", labels["j"])
        self.assertIn("CNN", labels["e"])
        self.assertEqual(display.normalize_dlss_preset({"dlss_preset": "k"}), {})
        self.assertEqual(display.normalize_dlss_preset({"dlss_preset": "bad"}),
                         {"dlss_preset": "default"})

    def test_fsr1_is_inside_the_fsr_family_and_fsr_version_preference(self):
        self.assertEqual(display.upscaling_family("fsr1"), "fsr")
        self.assertEqual(display.upscaling_family("fsr4lite"), "fsr")
        self.assertEqual(display.upscaling_family("dlss"), "dlss")
        options = display.upscaling_options(self.root)
        families = display.upscaling_family_options(options)
        self.assertEqual([value for value, _ in families], ["off", "taau", "fsr", "xess"])
        fsr_versions = [value for value, _ in options if value in display.FSR_VERSION_CHOICES]
        self.assertEqual(fsr_versions, ["fsr1", "fsr3"])
        self.assertEqual(display.preferred_fsr_choice(fsr_versions), "fsr3")
        self.assertEqual(display.preferred_fsr_choice(
            ["fsr1", "fsr3", "fsr4lite", "fsr4"]), "fsr4")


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
