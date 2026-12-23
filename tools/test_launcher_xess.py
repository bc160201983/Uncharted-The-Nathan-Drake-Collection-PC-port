"""Launcher XeSS option and runtime version picker (launcher/uncharted_launcher.pyw)."""
import importlib.machinery
import importlib.util
import hashlib
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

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
        self.assertNotIn("xess_dll", self.launcher.INI_DEFAULTS)
        source = LAUNCHER.read_text(encoding="utf-8")
        self.assertNotIn('Row("XeSS version")', source)
        self.assertNotIn("xess_version_row", source)

    def test_xess_upscaling_label_lists_downloaded_runtime_version(self):
        self.assertEqual(self.display.xess_label(self.root), "XeSS")
        self.touch("libxess.dll")
        self.touch("libxess-3.0.2.dll")
        self.touch("libxess_fg.dll")  # Frame Generation DLL: not an SR runtime
        from unittest import mock
        with mock.patch.object(self.display.dlls, "read_file_version",
                               return_value=(3, 0, 2, 0)):
            self.assertEqual(self.display.xess_label(self.root), "XeSS 3.0.2")
            self.assertIn(("xess", "XeSS 3.0.2"), self.launcher.upscaling_options())

    def test_aa_sharpening_supports_xess_but_not_taa_off_or_fsr1(self):
        self.assertEqual(self.display.aa_sharpen_effective(True, 0.3, "xess", False), (True, 0.3))
        for choice in ("off", "taa", "fsr1"):
            self.assertEqual(self.display.aa_sharpen_effective(True, 0.3, choice, False),
                             (False, 0.0))

    def test_xess_label_uses_recorded_sdk_3_0_2_release_version(self):
        data = b"MZ" + b"x" * 32
        path = self.out / "libxess.dll"
        path.write_bytes(data)
        state = self.root / "analysis" / "uncharted-user" / "vendor-dlls.json"
        state.parent.mkdir(parents=True)
        state.write_text(json.dumps({"schema": 1, "components": {"intel_xess": {
            "version": "3.0.2",
            "files": {"libxess.dll": {"version": "2.0.2.68",
                                      "sha256": hashlib.sha256(data).hexdigest(),
                                      "size": len(data)}}}}}), encoding="utf-8")
        with mock.patch.object(self.display.dlls, "read_file_version",
                               return_value=(2, 0, 2, 68)):
            self.assertEqual(self.display.xess_runtime_version(self.root), "3.0.2")
            self.assertEqual(self.display.xess_label(self.root), "XeSS 3.0.2")
            path.write_bytes(data + b"manual replacement")
            self.assertEqual(self.display.xess_runtime_version(self.root), "2.0.2.68")


if __name__ == "__main__":
    unittest.main()
