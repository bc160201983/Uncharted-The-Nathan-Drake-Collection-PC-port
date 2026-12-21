"""The launcher's performance-counter items match the runtime's overlay keys."""
import ast
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = ROOT / "launcher" / "uncharted_launcher.pyw"
SETTINGS = ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_settings.cpp"


class LauncherOverlayItemsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tree = ast.parse(LAUNCHER.read_text(encoding="utf-8-sig"))
        cls.defaults = None
        cls.items = None
        for node in ast.walk(tree):
            if not isinstance(node, ast.Assign):
                continue
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id == "INI_DEFAULTS":
                    cls.defaults = ast.literal_eval(node.value)
                if isinstance(target, ast.Name) and target.id == "OVERLAY_ITEMS":
                    cls.items = ast.literal_eval(node.value)
        source = SETTINGS.read_text(encoding="utf-8")
        match = re.search(r"overlay_keys\[\]\s*=\s*\{(.*?)\};", source, re.S)
        assert match, "overlay_keys array not found in gow3_settings.cpp"
        cls.runtime_keys = re.findall(r'"(overlay_[a-z_]+)"', match.group(1))

    def test_items_match_runtime_keys_and_defaults(self):
        self.assertIsNotNone(self.items)
        self.assertIsNotNone(self.defaults)
        keys = [key for key, _label in self.items]
        self.assertEqual(len(keys), len(set(keys)))
        self.assertEqual(set(keys), set(self.runtime_keys))
        self.assertEqual(len(keys), 10)
        for key in keys:
            self.assertIn(key, self.defaults)

    def test_feature_items_are_present_and_default_on(self):
        labels = dict(self.items)
        for key in ("overlay_frame_gen", "overlay_hdr", "overlay_latency"):
            self.assertIn(key, labels)
            self.assertEqual(self.defaults[key], "1")


if __name__ == "__main__":
    unittest.main()
