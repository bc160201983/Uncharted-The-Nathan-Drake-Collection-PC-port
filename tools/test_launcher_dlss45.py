"""Headless Tk tests of the launcher's DLSS 4.5 sharpening/RCAS disable state.

All launcher paths are redirected to a temporary port root and user folder, so the real
launcher settings and DLLs are never read or written. The version reader is mocked because
the test DLLs are tiny placeholder files without Windows version resources.

Run: python tools/test_launcher_dlss45.py
"""
import importlib.machinery
import importlib.util
import json
import sys
import tempfile
import tkinter as tk
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
_loader = importlib.machinery.SourceFileLoader("uncharted_launcher_dlss45_tests",
                                               str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)

DLSS45 = (310, 9, 16, 0)
DLSS_OLD = (3, 7, 20, 0)


class LauncherDlss45Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._detect_gpu = launcher.Launcher.detect_gpu
        launcher.Launcher.detect_gpu = lambda self: None

    @classmethod
    def tearDownClass(cls):
        launcher.Launcher.detect_gpu = cls._detect_gpu

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.tmp = Path(self.folder.name)
        self.port = self.tmp / "port"
        self.out = self.port / "gow3_pc" / "out"
        self.out.mkdir(parents=True)
        (self.out / "gow3_dlss.dll").write_bytes(b"MZ")  # bridge: offers DLSS in the picker
        self.user = self.port / "analysis" / "uncharted-user"
        self.user.mkdir(parents=True)
        self.old_globals = {name: getattr(launcher, name)
                            for name in ("ROOT", "USER_DIR", "INI_FILE", "CONFIG_FILE",
                                         "PREFIX_CONFIG_FILE")}
        launcher.ROOT = self.port
        launcher.USER_DIR = self.user
        launcher.INI_FILE = self.user / "probe.ini"
        launcher.CONFIG_FILE = self.tmp / "launcher.json"
        launcher.PREFIX_CONFIG_FILE = launcher.CONFIG_FILE
        launcher.CONFIG_FILE.write_text(json.dumps({
            "check_updates": False, "game": "u2", "version": 10,
            "games": {key: {"preset": "medium", "resolution": "1920x1080", "aspect": "16:9",
                            "multithreaded": False, "save_profile": "1", "upscale": "off"}
                      for key in launcher.GAME_KEYS},
        }), encoding="utf-8")
        self.version = [None]

        def read_version(path):
            return self.version[0] if Path(path).name == "nvngx_dlss.dll" else None

        self.reader = mock.patch.object(launcher.dlls, "read_file_version", side_effect=read_version)
        self.reader_mock = self.reader.start()
        self.addCleanup(self.reader.stop)
        self.app = None

    def tearDown(self):
        if self.app is not None:
            self.app.root.destroy()
        for name, value in self.old_globals.items():
            setattr(launcher, name, value)

    def write_ini(self, text):
        for game in launcher.GAME_KEYS:
            (self.user / f"probe-{game}.ini").write_text(text, encoding="utf-8")

    def make_app(self, ini, version=None, create_dll=True):
        self.version[0] = version
        if create_dll and version is not None:
            (self.out / "nvngx_dlss.dll").write_bytes(b"MZ")
        self.write_ini(ini)
        root = None
        try:
            root = tk.Tk()
            root.withdraw()
        except tk.TclError as error:
            if root is not None:
                root.destroy()
            self.skipTest(f"Tk unavailable: {error}")
        self.app = launcher.Launcher(root)
        return self.app

    def assert_dlss45_disabled(self, app):
        self.assertEqual(app.dlss_version(), DLSS45)
        self.assertTrue(app.dlss_is_45())
        self.assertTrue(app.dlss45_active())
        self.assertFalse(app.aa_sharpen_toggle.enabled)
        self.assertFalse(app.aa_sharpen_toggle.value)
        self.assertFalse(app.aa_sharpness_widget.enabled)
        self.assertEqual(app.aa_sharpness_widget.value, "0.00")
        self.assertFalse(app.rcas_widget.enabled)
        self.assertEqual(app.rcas_widget.value, "off")
        self.assertIn("Disabled for DLSS 4.5", app.aa_sharpen_control.hint_label.cget("text"))
        self.assertIn("Disabled for DLSS 4.5", app.aa_sharpness_control.hint_label.cget("text"))
        self.assertIn("Disabled for DLSS 4.5", app.rcas_control.hint_label.cget("text"))

    def test_startup_with_existing_dlss45_disables_controls(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS45)
        self.assert_dlss45_disabled(app)

    def test_choosing_dlss_after_launch_disables_controls(self):
        app = self.make_app("upscaler=off\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS45)
        self.assertTrue(app.rcas_widget.enabled)
        app.change_upscaling("dlss")
        self.assert_dlss45_disabled(app)
        app.change_upscaling("off")
        self.assertTrue(app.rcas_widget.enabled)
        self.assertEqual(app.rcas_widget.value, "75")
        self.assertEqual(app.ini["sharpen"], "1")  # stored for non-DLSS upscalers
        self.assertEqual(app.ini["rcas_strength"], "75")

    def test_dll_downloaded_during_session_disables_controls(self):
        app = self.make_app("upscaler=off\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", None, create_dll=False)
        app.change_upscaling("dlss")
        self.assertEqual(app.dlss_version(), None)
        self.assertTrue(app.aa_sharpness_widget.enabled)  # no DLL yet
        # The launcher's download worker installs the DLL and the poll refreshes the status.
        self.version[0] = DLSS45
        (self.out / "nvngx_dlss.dll").write_bytes(b"MZ")
        state = {"progress": (0, 0), "done": True, "error": None,
                 "result": {"version": "310.9.16"}}
        app.dll_busy = "nvidia_dlss"
        with mock.patch.object(launcher.messagebox, "showinfo"), \
                mock.patch.object(launcher.messagebox, "showerror"), \
                mock.patch.object(launcher.messagebox, "showwarning"):
            app._dll_update_poll("nvidia_dlss", state)
        self.assertIsNone(app.dll_busy)
        self.assert_dlss45_disabled(app)

    def test_stale_manager_status_falls_back_to_the_file(self):
        # The manager cached an old version at startup; the real file is now 310.9.16.0.
        app = self.make_app("upscaler=off\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS_OLD)
        self.version[0] = DLSS45
        self.assertEqual(
            app.dll_results["nvidia_dlss"]["status"]["files"]["nvngx_dlss.dll"]["version"],
            DLSS_OLD)
        (self.out / "nvngx_dlss.dll").write_bytes(b"MZ45")  # the file on disk was replaced too
        self.assertEqual(app.dlss_version(), DLSS45)
        app.change_upscaling("dlss")
        self.assert_dlss45_disabled(app)

    def test_version_lookup_is_cached_until_the_file_changes(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS45)
        app.dlss_version()
        calls = self.reader_mock.call_count
        app.dlss_version()
        app.sync_sharpening()
        self.assertEqual(self.reader_mock.call_count, calls)
        (self.out / "nvngx_dlss.dll").write_bytes(b"MZ45")
        self.assertEqual(app.dlss_version(), DLSS45)
        self.assertGreater(self.reader_mock.call_count, calls)

    def test_sharpness_choices_cover_the_runtime_range_and_highlight_nearest_step(self):
        self.assertEqual(max(float(key) for key, _ in launcher.AA_SHARPNESS_CHOICES), 2.0)
        self.assertEqual(launcher.nearest_choice("0.37", launcher.AA_SHARPNESS_CHOICES), "0.30")
        app = self.make_app("upscaler=fsr3\nfsr1=0\nsharpen=1\nsharpness=0.37\nrcas=1\n"
                            "rcas_strength=75\n", DLSS_OLD)
        self.assertEqual(app.aa_sharpness_widget.value, "0.37")
        self.assertEqual(app.aa_sharpness_widget.display, "0.30")
        self.assertEqual(app.aa_sharpness_widget.labels["0.30"].cget("bg"), launcher.GOLD)

    def test_refresh_without_manager_still_syncs_sharpening(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS45)
        app.dlls = None
        app.ini["upscaler"] = "off"  # force sync_sharpening to re-enable, then call refresh
        app.refresh_dll_ui()
        self.assertTrue(app.rcas_widget.enabled)  # stale until an upscaler sync runs
        app.ini["upscaler"] = "dlss"
        app.refresh_dll_ui()
        self.assertFalse(app.rcas_widget.enabled)
        self.assertFalse(app.aa_sharpness_widget.enabled)

    def test_non_45_dlss_keeps_sharpening_enabled(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS_OLD)
        self.assertFalse(app.dlss_is_45())
        self.assertFalse(app.dlss45_active())
        self.assertTrue(app.aa_sharpen_toggle.enabled)
        self.assertTrue(app.aa_sharpen_toggle.value)
        self.assertTrue(app.aa_sharpness_widget.enabled)
        self.assertEqual(app.aa_sharpness_widget.value, "0.30")
        self.assertTrue(app.rcas_widget.enabled)
        self.assertEqual(app.rcas_widget.value, "75")
        for control in (app.aa_sharpen_control, app.aa_sharpness_control, app.rcas_control):
            self.assertNotIn("Disabled for DLSS 4.5", control.hint_label.cget("text"))

    def test_dlss45_guards_block_stored_value_changes(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\nrcas=1\n"
                            "rcas_strength=75\n", DLSS45)
        app.change_aa_sharpen(False)
        app.change_aa_sharpness("1.00")
        app.change_sharpening("100")
        app.change_sharpening("off")
        self.assertEqual(app.ini["sharpen"], "1")
        self.assertEqual(app.ini["sharpness"], "0.30")
        self.assertEqual(app.ini["rcas"], "1")
        self.assertEqual(app.ini["rcas_strength"], "75")
        self.assert_dlss45_disabled(app)

    def test_long_upscaling_and_dlss_preset_lists_use_compact_dropdowns(self):
        app = self.make_app("upscaler=dlss\nfsr1=0\nsharpen=1\nsharpness=0.30\n"
                            "rcas=1\nrcas_strength=75\n", DLSS45)
        self.assertIsInstance(app.widgets["upscaling"], launcher.Dropdown)
        self.assertIsInstance(app.widgets["dlss_preset"], launcher.Dropdown)
        self.assertIn("DLSS 4.5 (310.9.16)", app.widgets["upscaling"].cget("text"))
        self.assertTrue(app.dlss_preset_row.winfo_manager())
        app.widgets["dlss_preset"].set("k")
        self.assertIn("Preset K - Transformer", app.widgets["dlss_preset"].cget("text"))
        app.change_upscaling("fsr3")
        self.assertFalse(app.dlss_preset_row.winfo_manager())


if __name__ == "__main__":
    unittest.main()
