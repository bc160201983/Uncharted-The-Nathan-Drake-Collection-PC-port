"""Checks for the regional Asian-text language unlock (#108)."""
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402


class LanguageUnlockTests(unittest.TestCase):
    def test_regional_mask_patch_sets_the_three_asian_text_bits(self):
        description, variants = probe.LANGUAGE_MASK_PATCH
        self.assertIn("Japanese, Korean and Chinese", description)
        self.assertEqual(len(variants), 1)
        pattern, offset, original, replacement = variants[0]
        self.assertEqual(pattern, "02000000 01010100 12000000 ffdc1c00 01c01000")
        self.assertEqual(offset, 12)
        self.assertEqual(original, bytes.fromhex("ffdc1c00"))
        self.assertEqual(replacement, bytes.fromhex("ffff1c00"))
        old = int.from_bytes(original, "little")
        new = int.from_bytes(replacement, "little")
        self.assertEqual(new, old | (1 << 8) | (1 << 9) | (1 << 13))
        self.assertEqual(new & 0x1fffff, 0x1cffff)

    def test_unlock_is_wired_with_an_opt_out(self):
        source = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertIn('if os.environ.get("UNCHARTED_LANGUAGE_UNLOCK", "1") != "0":', source)
        self.assertIn("patches.append(LANGUAGE_MASK_PATCH)", source)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn('"unlock_languages": True', launcher)
        self.assertIn('env["UNCHARTED_LANGUAGE_UNLOCK"] = "1" if self.config.get("unlock_languages", True) else "0"',
                      launcher)
        self.assertIn("Unlock regionally locked languages", launcher)
        self.assertIn("This unlocks text and subtitles only. Some voice packs ", launcher)
        self.assertIn("may not be installed in your copy", launcher)
        self.assertIn("Advanced -> Import language audio", launcher)
        self.assertNotIn("Unlock Japanese, Korean and Chinese text (experimental)", launcher)


if __name__ == "__main__":
    unittest.main()
