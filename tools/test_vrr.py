"""VRR optimization helpers shared with the launcher (formula, user-lock precedence, VSync).

Run: python tools/test_vrr.py
"""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
import display_options as display  # noqa: E402


class VrrTests(unittest.TestCase):
    def test_formula_matches_runtime(self):
        # dVrr = R - R^2/3600; dVrr -= 0.005*dVrr + 0.0015 (Special K current main), <= 120 Hz.
        self.assertAlmostEqual(display.vrr_optimal_fps(60.0), 58.7035, places=6)
        self.assertAlmostEqual(display.vrr_optimal_fps(75.0), 73.0688125, places=6)
        self.assertAlmostEqual(display.vrr_optimal_fps(100.0), 96.7346111111, places=6)
        self.assertAlmostEqual(display.vrr_optimal_fps(120.0), 115.4185, places=6)
        self.assertEqual(display.vrr_optimal_fps(120.001), 0.0)
        self.assertEqual(display.vrr_optimal_fps(144.0), 0.0)
        self.assertEqual(display.vrr_optimal_fps(0.0), 0.0)

    def test_respects_lower_lock(self):
        self.assertEqual(display.vrr_effective_limit(120, 120.0), (115.4185, True))
        self.assertEqual(display.vrr_effective_limit(0, 120.0), (115.4185, True))
        self.assertEqual(display.vrr_effective_limit(60, 60.0), (58.7035, True))
        self.assertEqual(display.vrr_effective_limit(100, 120.0), (100.0, False))
        self.assertEqual(display.vrr_effective_limit(30, 60.0), (30.0, False))
        self.assertEqual(display.vrr_effective_limit(115, 120.0), (115.0, False))
        self.assertEqual(display.vrr_effective_limit(120, 144.0), (120.0, False))
        self.assertEqual(display.vrr_effective_limit(120, 120.0, enabled=False), (120.0, False))

    def test_vrr_forces_vsync(self):
        self.assertFalse(display.vrr_effective_vsync(False, False))
        self.assertTrue(display.vrr_effective_vsync(True, False))
        self.assertTrue(display.vrr_effective_vsync(False, True))
        self.assertTrue(display.vrr_effective_vsync(True, True))


if __name__ == "__main__":
    unittest.main()
