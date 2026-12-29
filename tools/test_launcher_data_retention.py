"""Launcher settings survive updates and migrate out of the legacy %APPDATA% location (#108 follow-up)."""
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))

_loader = importlib.machinery.SourceFileLoader("uncharted_launcher_retention_tests",
                                               str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)
import apply_update  # noqa: E402
import probe_uncharted as probe  # noqa: E402


class ConfigRetentionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.tmp = Path(self.temp.name)
        self.user = self.tmp / "user"
        self.user.mkdir()
        self.old = {name: getattr(launcher, name) for name in
                    ("ROOT", "USER_DIR", "INI_FILE", "CONFIG_FILE", "PREFIX_CONFIG_FILE",
                     "PORTABLE_CONFIG_FILE", "LEGACY_CONFIG_FILE", "WINE")}
        self.addCleanup(self._restore)
        launcher.ROOT = self.tmp / "port"
        launcher.USER_DIR = self.user
        launcher.INI_FILE = self.user / "probe.ini"
        launcher.PORTABLE_CONFIG_FILE = self.user / "launcher.json"
        launcher.CONFIG_FILE = launcher.PORTABLE_CONFIG_FILE
        launcher.PREFIX_CONFIG_FILE = self.tmp / "appdata" / "launcher.json"
        launcher.LEGACY_CONFIG_FILE = launcher.PREFIX_CONFIG_FILE
        launcher.WINE = False

    def _restore(self):
        for name, value in self.old.items():
            setattr(launcher, name, value)

    def legacy_config(self):
        return {
            "version": 11, "game": "u3", "language": "0", "game_dir": "D:/Games/UC",
            "diagnostics": True, "qte_hold": True, "debug_menu": True, "unlock_languages": False,
            "mouse_sens": "2.5", "window_xy": [120, 80], "custom_user_key": {"keep": [1, 2, 3]},
            "games": {
                "u1": {"preset": "custom", "resolution": "2560x1440", "aspect": "21:9",
                       "hud": "edges", "hud_wide_aspect": "screen", "upscale": "dlss",
                       "multithreaded": True, "save_profile": "2", "mouse_sens": "2.5",
                       "gyro": True, "gyro_sens": "3.25"},
            },
        }

    def test_first_run_migrates_legacy_appdata_settings_without_deleting_them(self):
        legacy_text = json.dumps(self.legacy_config(), indent=2)
        launcher.PREFIX_CONFIG_FILE.parent.mkdir(parents=True)
        launcher.PREFIX_CONFIG_FILE.write_text(legacy_text, encoding="utf-8")
        self.assertFalse(launcher.PORTABLE_CONFIG_FILE.exists())

        config = launcher.read_config()

        self.assertEqual(config["game"], "u3")
        self.assertEqual(config["language"], "0")
        self.assertEqual(config["game_dir"], "D:/Games/UC")
        self.assertIs(config["qte_hold"], True)
        self.assertIs(config["debug_menu"], True)
        self.assertIs(config["unlock_languages"], False)
        self.assertEqual(config["window_xy"], [120, 80])
        self.assertEqual(config["custom_user_key"], {"keep": [1, 2, 3]})
        self.assertEqual(config["games"]["u1"]["resolution"], "2560x1440")
        self.assertEqual(config["games"]["u1"]["aspect"], "21:9")
        self.assertEqual(config["games"]["u1"]["upscale"], "dlss")
        self.assertEqual(config["games"]["u1"]["mouse_sens"], "2.5")
        self.assertIs(config["games"]["u1"]["gyro"], True)
        self.assertEqual(config["games"]["u1"]["gyro_sens"], "3.25")
        self.assertEqual(config["version"], 12)
        # #467/#458: the 5 s performance log is off after the update unless turned back on.
        self.assertIs(launcher.LAUNCHER_DEFAULTS["diagnostics"], False)
        self.assertIs(config["diagnostics"], False)
        # The migrated options are already saved in the update-preserved user folder.
        portable = json.loads(launcher.PORTABLE_CONFIG_FILE.read_text(encoding="utf-8"))
        self.assertEqual(portable["custom_user_key"], {"keep": [1, 2, 3]})
        self.assertEqual(portable["language"], "0")
        self.assertIs(portable["debug_menu"], True)
        # The legacy file is a fallback copy only and is not edited or removed.
        self.assertEqual(launcher.PREFIX_CONFIG_FILE.read_text(encoding="utf-8"), legacy_text)

    def test_existing_portable_settings_win_over_stale_legacy_copy(self):
        launcher.PREFIX_CONFIG_FILE.parent.mkdir(parents=True)
        launcher.PREFIX_CONFIG_FILE.write_text(json.dumps(self.legacy_config()), encoding="utf-8")
        portable = {"version": 11, "game": "u2", "language": "8", "qte_hold": False}
        launcher.PORTABLE_CONFIG_FILE.write_text(json.dumps(portable), encoding="utf-8")
        config = launcher.read_config()
        self.assertEqual(config["game"], "u2")
        self.assertEqual(config["language"], "8")
        self.assertIs(config["qte_hold"], False)
        self.assertNotIn("custom_user_key", config)

    def test_round_trip_keeps_every_custom_setting(self):
        config = launcher.read_config()
        config.update({"version": 11, "game": "u2", "language": "10", "qte_hold": True,
                       "debug_menu": True, "unlock_languages": False, "game_dir": "E:/UC",
                       "custom_user_key": {"keep": True}})
        launcher.write_config(config)
        again = launcher.read_config()
        for key in ("game", "language", "qte_hold", "debug_menu", "unlock_languages", "game_dir",
                    "custom_user_key"):
            self.assertEqual(again[key], config[key], key)


class UpdateRetentionTests(unittest.TestCase):
    def test_apply_update_keeps_and_backs_up_settings(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            root, staged = tmp / "root", tmp / "staged"
            user = root / "analysis" / "uncharted-user"
            user.mkdir(parents=True)
            (root / "old-program.exe").write_text("old", encoding="utf-8")
            (root / "installed-files.txt").write_text("old-program.exe\nnew-program.exe\n", encoding="utf-8")
            (user / "launcher.json").write_text('{"game":"u3","language":"0"}', encoding="utf-8")
            (user / "probe.ini").write_text("hdr=1\n", encoding="utf-8")
            (user / "probe-u1.ini").write_text("mouse_sens=2.5\n", encoding="utf-8")
            appdata = tmp / "appdata"
            legacy = appdata / "Uncharted Launcher" / "launcher.json"
            legacy.parent.mkdir(parents=True)
            legacy.write_text('{"game":"u2"}', encoding="utf-8")
            (staged / "analysis" / "uncharted-user").mkdir(parents=True)
            (staged / "analysis" / "uncharted-user" / "disabled-optimizations.txt").write_text("default\n", encoding="utf-8")
            (staged / "new-program.exe").write_text("new", encoding="utf-8")
            with mock.patch.dict(os.environ, {"APPDATA": str(appdata)}):
                apply_update.apply(root, staged, lambda _: None)
                backup = root / apply_update.BACKUP
                self.assertEqual((backup / "analysis/uncharted-user/launcher.json").read_text(encoding="utf-8"),
                                 '{"game":"u3","language":"0"}')
                self.assertEqual((backup / "analysis/uncharted-user/probe-u1.ini").read_text(encoding="utf-8"),
                                 "mouse_sens=2.5\n")
                self.assertEqual((backup / "appdata-launcher.json").read_text(encoding="utf-8"), '{"game":"u2"}')
                self.assertEqual((user / "launcher.json").read_text(encoding="utf-8"), '{"game":"u3","language":"0"}')
                self.assertEqual((user / "probe.ini").read_text(encoding="utf-8"), "hdr=1\n")
                self.assertEqual((user / "probe-u1.ini").read_text(encoding="utf-8"), "mouse_sens=2.5\n")
                self.assertTrue((root / "new-program.exe").is_file())
                # If anything later removes a settings file, the update's own snapshot restores it.
                (user / "launcher.json").unlink()
                legacy.unlink()
                restored = apply_update.restore_missing_settings(root, backup)
                self.assertIn("analysis/uncharted-user/launcher.json", restored)
                self.assertEqual((user / "launcher.json").read_text(encoding="utf-8"), '{"game":"u3","language":"0"}')
                self.assertEqual(legacy.read_text(encoding="utf-8"), '{"game":"u2"}')


class VersionTests(unittest.TestCase):
    def test_version_and_notes_are_0_9_5(self):
        self.assertEqual((ROOT / "tools" / "VERSION").read_text(encoding="utf-8").strip(), "0.9.5")
        notes = (ROOT / "tools" / "release-notes" / "v0.9.5.md").read_text(encoding="utf-8")
        self.assertIn("0.9.5", notes)
        self.assertTrue((ROOT / "tools" / "release-notes" / "v0.9.4.md").is_file())
        self.assertTrue((ROOT / "tools" / "release-notes" / "v0.9.3.md").is_file())
        self.assertTrue((ROOT / "tools" / "release-notes" / "v0.9.2.md").is_file())

    def test_source_version_does_not_enable_tree_updates(self):
        import updater
        tree = ROOT.parent  # this checkout
        self.assertIsNotNone(updater.source_version(ROOT))
        self.assertEqual(updater.version_text(updater.source_version(ROOT)), "0.9.5")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir()
            (root / "tools" / "VERSION").write_text("0.9.5\n", encoding="ascii")
            self.assertIsNone(updater.installed_version(root))
            self.assertEqual(updater.source_version(root), (0, 9, 5))


class ArchiveRetentionTests(unittest.TestCase):
    def test_release_archive_never_ships_the_user_analysis_tree(self):
        script = (ROOT / "tools" / "package_windows.sh").read_text(encoding="utf-8")
        self.assertNotIn('"$stage/analysis', script)
        self.assertNotIn('cp tools/defaults/disabled-optimizations.txt "$stage/analysis', script)
        self.assertIn("Never put analysis\\ into the package or archive", script)

    def test_first_run_creates_toggle_default_without_overwriting_user_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            user = Path(tmp) / "uncharted-user"
            user.mkdir()
            probe.ensure_user_defaults(user)
            toggle = user / "disabled-optimizations.txt"
            self.assertEqual(toggle.read_text(encoding="ascii"), "0\n")
            toggle.write_text("4096\n", encoding="ascii")
            probe.ensure_user_defaults(user)
            self.assertEqual(toggle.read_text(encoding="ascii"), "4096\n")


if __name__ == "__main__":
    unittest.main()
