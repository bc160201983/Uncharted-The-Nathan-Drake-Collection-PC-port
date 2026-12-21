"""Launcher low-latency row: one vendor API per GPU (NVIDIA Reflex or AMD Anti-Lag)."""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "launcher"))
import latency_options as latency  # noqa: E402


class LatencyTests(unittest.TestCase):
    def test_vendor_selection_and_single_row(self):
        self.assertEqual(latency.gpu_vendor("NVIDIA GeForce RTX 5080"), "nvidia")
        self.assertEqual(latency.gpu_vendor("AMD Radeon RX 7900 XTX"), "amd")
        self.assertEqual(latency.gpu_vendor("Intel(R) Arc(TM) A770 Graphics"), "intel")
        self.assertIsNone(latency.gpu_vendor("Some GPU"))
        self.assertIsNone(latency.gpu_vendor(None))

        nvidia = latency.latency_choice("NVIDIA GeForce RTX 5080")
        self.assertEqual(nvidia["key"], "reflex")
        self.assertEqual(nvidia["label"], "NVIDIA Reflex")
        amd = latency.latency_choice("AMD Radeon RX 7900 XTX")
        self.assertEqual(amd["key"], "anti_lag")
        self.assertEqual(amd["label"], "AMD Anti-Lag")

        # Only the offered keys may be chosen; there is no Intel XeLL in this port.
        self.assertIsNone(latency.latency_choice("NVIDIA GeForce RTX 5080", ("anti_lag",)))
        self.assertIsNone(latency.latency_choice("AMD Radeon RX 7900 XTX", ("reflex",)))
        self.assertIsNone(latency.latency_choice("Intel Arc A770"))
        self.assertIsNone(latency.latency_choice("Unknown GPU"))

    def test_default_supported_keys_are_reflex_and_anti_lag(self):
        self.assertEqual(latency.latency_choice("NVIDIA GeForce RTX 5080")["key"], "reflex")
        self.assertEqual(latency.latency_choice("AMD Radeon RX 7900 XTX")["key"], "anti_lag")

    def test_reflex_is_locked_while_frame_generation_is_selected(self):
        for value in ("0", "3", "", "off"):
            ini = {"frame_gen": value}
            with self.subTest(value=value):
                self.assertFalse(latency.frame_gen_selected(ini))
                self.assertFalse(latency.reflex_locked(ini))
        for value in ("1", "2", "dlss", "fsr3"):
            ini = {"frame_gen": value}
            with self.subTest(value=value):
                self.assertTrue(latency.frame_gen_selected(ini))
                self.assertTrue(latency.reflex_locked(ini))

    def test_fsr3_frame_generation_is_2x_only(self):
        for value in ("2", "fsr3"):
            with self.subTest(value=value):
                self.assertTrue(latency.frame_gen_is_fsr3({"frame_gen": value}))
        for value in ("0", "1", "3", "dlss", "off", ""):
            with self.subTest(value=value):
                self.assertFalse(latency.frame_gen_is_fsr3({"frame_gen": value}))


if __name__ == "__main__":
    unittest.main()
