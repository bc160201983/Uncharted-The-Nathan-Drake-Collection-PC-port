"""Launcher XeSS option and runtime version picker (launcher/uncharted_launcher.pyw)."""
import importlib.machinery
import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = REPO_ROOT / "launcher" / "uncharted_launcher.pyw"


def load_launcher():
    launcher_dir = str(LAUNCHER.parent)
    if launcher_dir not in sys.path:
        sys.path.insert(0, launcher_dir)
    loader = importlib.machinery.SourceFileLoader("uncharted_launcher_xess_test", str(LAUNCHER))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class LauncherXessTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.launcher = load_launcher()
        cls.display = cls.launcher.display

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.out = self.root / "gow3_pc" / "out"
        self.out.mkdir(parents=True)
        self.original_root = self.launcher.ROOT
        self.launcher.ROOT = self.root
        self.addCleanup(setattr, self.launcher, "ROOT", self.original_root)

    def touch(self, name):
        (self.out / name).write_bytes(b"")
        return name

    def test_xess_is_always_offered_and_has_defaults(self):
        options = self.launcher.upscaling_options()
        self.assertIn(("xess", "XeSS"), options)
        self.assertEqual([label for value, label in options if value == "xess"], ["XeSS"])
        self.assertIn("xess", self.launcher.TEMPORAL_UPSCALERS)
        self.assertEqual(self.launcher.upscaling_choice({"upscaler": "xess"}), "xess")
        self.assertEqual(self.launcher.INI_DEFAULTS["xess_dll"], "")

    def test_xess_version_picker_lists_default_and_installed_versions(self):
        self.assertEqual(self.display.xess_version_options(self.root),
                         [("", "Default (libxess.dll)")])
        self.touch("libxess.dll")
        self.touch("libxess-2.9.0.dll")
        self.touch("libxess-2.10.0.dll")
        self.touch("libxess-3.0.2.dll")
        self.touch("libxess_fg.dll")  # Frame Generation DLL: not an SR runtime
        self.assertEqual(self.display.xess_version_options(self.root), [
            ("", "Default (libxess.dll)"),
            ("libxess-3.0.2.dll", "XeSS 3.0.2"),
            ("libxess-2.10.0.dll", "XeSS 2.10.0"),
            ("libxess-2.9.0.dll", "XeSS 2.9.0"),
        ])

    def test_xess_version_picker_without_default_runtime(self):
        self.touch("libxess-3.0.2.dll")
        self.assertEqual(self.display.xess_version_options(self.root), [
            ("", "Default (libxess.dll)"),
            ("libxess-3.0.2.dll", "XeSS 3.0.2"),
        ])
        self.assertIn(("xess", "XeSS"), self.launcher.upscaling_options())

    def test_aa_sharpening_supports_xess_but_not_taa_off_or_fsr1(self):
        self.assertEqual(self.display.aa_sharpen_effective(True, 0.3, "xess", False), (True, 0.3))
        for choice in ("off", "taa", "fsr1"):
            self.assertEqual(self.display.aa_sharpen_effective(True, 0.3, choice, False),
                             (False, 0.0))


if __name__ == "__main__":
    unittest.main()
