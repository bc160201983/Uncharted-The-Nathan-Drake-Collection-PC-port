"""Static checks for the opt-in Naughty Dog debug-menu patch (#399)."""
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402


class DebugMenuTests(unittest.TestCase):
    def test_all_three_games_set_the_debug_flag_and_jump(self):
        self.assertEqual(set(probe.DEBUG_MENU_PATCHES), set(probe.PATCHES))
        for executable, groups in probe.DEBUG_MENU_PATCHES.items():
            self.assertEqual(len(groups), 1)
            description, variants = groups[0]
            self.assertIn("debug menu enabled", description)
            self.assertEqual(len(variants), 1)
            pattern, edits = variants[0]
            self.assertRegex(pattern, r"^80 b[bf] ba 39 00 00 00 74 36 c6 ")
            self.assertEqual(edits, [
                (6, bytes.fromhex("00"), bytes.fromhex("01")),
                (7, bytes.fromhex("74"), bytes.fromhex("eb")),
            ])

    def test_patch_sets_the_debug_flag_and_runs_the_init_block(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / "image.bin"
            original = bytes.fromhex(
                "00 80 bf ba 39 00 00 00 74 36 c6 87 16 4c 00 00 01 c6 87 02 00")
            image.write_bytes(original)
            probe.apply_patches(image, probe.DEBUG_MENU_PATCHES["big3-ps4_Shipping.elf"])
            patched = image.read_bytes()
            self.assertEqual(patched, bytes.fromhex(
                "00 80 bf ba 39 00 00 01 eb 36 c6 87 16 4c 00 00 01 c6 87 02 00"))

    def test_debug_menu_is_opt_in_and_wired_through_launcher(self):
        source = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertIn('if os.environ.get("UNCHARTED_DEBUG_MENU", "0") == "1":', source)
        self.assertIn("patches.extend(DEBUG_MENU_PATCHES.get(executable, []))", source)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn('"debug_menu": False', launcher)
        self.assertIn('env["UNCHARTED_DEBUG_MENU"] = "1" if self.config.get("debug_menu", False) else "0"', launcher)
        self.assertIn("Naughty Dog debug menu (experimental)", launcher)
        self.assertIn("L3 + Touchpad Left", launcher)
        self.assertIn("L3 + Touchpad Right", launcher)


if __name__ == "__main__":
    unittest.main()
