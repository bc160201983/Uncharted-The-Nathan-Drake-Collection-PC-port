"""VRR optimization helpers shared with the launcher (formula, EDID parser, override, VSync).

Run: python tools/test_vrr.py
"""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))
import display_options as display  # noqa: E402
import probe_uncharted as probe  # noqa: E402


def blank_edid():
    edid = bytearray(256)
    edid[:8] = b"\x00\xff\xff\xff\xff\xff\xff\x00"
    edid[126] = 1
    ext = memoryview(edid)[128:256]
    ext[0] = 0x02
    ext[1] = 0x03
    ext[2] = 13
    return edid, ext


class VrrTests(unittest.TestCase):
    def test_formula_matches_runtime(self):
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

    def test_edid_amd_v1_requires_feature_bit_and_version(self):
        edid, ext = blank_edid()
        ext[4] = 0x68  # vendor tag, size 8
        ext[5:8] = b"\x1a\x00\x00"  # AMD OUI
        ext[8] = 1     # VSDB version 1
        ext[9] = 0     # feature caps: FreeSync off
        ext[10] = 48
        ext[11] = 144
        self.assertEqual(display.parse_edid_vrr(edid), (0, 0))
        ext[9] = 1
        self.assertEqual(display.parse_edid_vrr(edid), (48, 144))
        ext[8] = 0     # version 0 is malformed
        self.assertEqual(display.parse_edid_vrr(edid), (0, 0))

    def test_edid_amd_v3_extended_max_refresh_and_extra_bits(self):
        edid, ext = blank_edid()
        ext[4] = (3 << 5) | 15  # vendor tag, AMD VSDB v3 minimum length
        ext[5:8] = b"\x1a\x00\x00"
        payload = 5
        ext[payload + 3] = 3   # version
        ext[payload + 4] = 1   # FreeSync support
        ext[payload + 5] = 48  # min
        ext[payload + 6] = 60  # old max field, overridden by v3
        ext[payload + 13] = 144
        ext[payload + 14] = 0
        self.assertEqual(display.parse_edid_vrr(edid), (48, 144))
        # 21-byte v3 payload: extra upper max-refresh bits in payload[20].
        edid2, ext2 = blank_edid()
        ext2[4] = (3 << 5) | 21
        ext2[5:8] = b"\x1a\x00\x00"
        ext2[payload + 3] = 3
        ext2[payload + 4] = 1
        ext2[payload + 5] = 48
        ext2[payload + 13] = 144
        ext2[payload + 14] = 0
        ext2[payload + 20] = 1  # +1024
        self.assertEqual(display.parse_edid_vrr(edid2), (48, 1168))
        # v3 with only 14 payload bytes is malformed.
        edid3, ext3 = blank_edid()
        ext3[4] = (3 << 5) | 14
        ext3[5:8] = b"\x1a\x00\x00"
        ext3[payload + 3] = 3
        ext3[payload + 4] = 1
        ext3[payload + 5] = 48
        self.assertEqual(display.parse_edid_vrr(edid3), (0, 0))

    def test_edid_hdmi_forum_vsdb_and_scdb_validation(self):
        edid, ext = blank_edid()
        ext[4] = (3 << 5) | 12
        ext[5:8] = bytes.fromhex("d85dc4")  # HDMI Forum OUI 0xC45DD8
        # payload[3] is ext[8] (SCDS version), payload[8]/[9] are ext[13]/ext[14]
        ext[8] = 1
        ext[13] = 48
        ext[14] = 144
        self.assertEqual(display.parse_edid_vrr(edid), (48, 144))
        ext[8] = 0  # version 0 rejected
        self.assertEqual(display.parse_edid_vrr(edid), (0, 0))

        # HDMI Forum SCDB extended tag 0x79.
        scdb, ext = blank_edid()
        ext[4] = (7 << 5) | 12
        ext[5] = 0x79
        ext[8] = 1  # SCDS version
        ext[13] = 48
        ext[14] = 144
        self.assertEqual(display.parse_edid_vrr(scdb), (48, 144))
        ext[8] = 0
        self.assertEqual(display.parse_edid_vrr(scdb), (0, 0))

        self.assertTrue(display.parse_vrr_opt_in("VRROptimizeEnable=1;SwapEffectUpgradeEnable=1;"))
        self.assertFalse(display.parse_vrr_opt_in("VRROptimizeEnable=0;"))
        self.assertFalse(display.parse_vrr_opt_in(None))

    def test_launcher_and_runtime_gate_vrr_on_edid_or_explicit_override(self):
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn("if key == \"vrr\" and value == \"1\" and not display.vrr_available(self.ini):", launcher)
        self.assertIn("vrr_widget.set_enabled(supported)", launcher)
        self.assertIn("VRR optimization is unavailable: no VRR-capable display", launcher)
        self.assertIn("Force VRR optimization", launcher)
        runtime = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_overlay.cpp").read_text(encoding="utf-8")
        self.assertIn("if (Gow3Vrr::DisplaySupportsVrr()) {", runtime)
        self.assertIn("no VRR-capable display was detected", runtime)
        gpu = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3gpu.cpp").read_text(encoding="utf-8")
        self.assertIn("VrrOverrideRequested", gpu)
        self.assertNotIn("VRROptimizeEnable=", gpu)
        self.assertNotIn("rate is not enabled; VRR optimization unavailable", gpu)
        header = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_vrr.h").read_text(encoding="utf-8")
        self.assertIn("VrrOverrideRequested", header)
        self.assertIn("GOW3_VRR_FORCE", header)

    def test_explicit_vrr_override_allows_enabling_without_edid(self):
        with mock.patch.object(display, "vrr_display_supported", return_value=False):
            self.assertFalse(display.vrr_available({}))
            self.assertFalse(display.vrr_available({"vrr_override": "0"}))
            self.assertTrue(display.vrr_available({"vrr_override": "1"}))
            self.assertTrue(display.vrr_available({"vrr_override": "true"}))
        with mock.patch.object(display, "vrr_display_supported", return_value=True):
            self.assertTrue(display.vrr_available({"vrr_override": "0"}))

    def test_probe_exports_vrr_force_only_for_explicit_override(self):
        with tempfile.TemporaryDirectory() as tmp:
            ini = Path(tmp) / "probe-u1.ini"
            env = {"GOW3_CONFIG": str(ini), "GOW3_VRR_FORCE": "1"}
            ini.write_text("vrr=1\nvrr_override=0\n", encoding="utf-8")
            probe.apply_vrr_launch_env(env)
            self.assertNotIn("GOW3_VRR_FORCE", env)
            ini.write_text("vrr=1\nvrr_override=1\n", encoding="utf-8")
            probe.apply_vrr_launch_env(env)
            self.assertEqual(env["GOW3_VRR_FORCE"], "1")
        # Export happens even if GOW3_VBLANK_HZ was already set by the environment.
        with tempfile.TemporaryDirectory() as tmp:
            ini = Path(tmp) / "probe-u1.ini"
            ini.write_text("vrr=1\nvrr_override=1\n", encoding="utf-8")
            env = {"GOW3_CONFIG": str(ini), "GOW3_VBLANK_HZ": "60"}
            probe.apply_vrr_launch_env(env)
            self.assertEqual(env["GOW3_VRR_FORCE"], "1")
        source = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertNotIn('env.setdefault("GOW3_VRR_FORCE", "1")', source)


if __name__ == "__main__":
    unittest.main()
