"""RecompLauncher support tests: manifest, windowless --prepare mode, data paths and updater opt-out."""
import argparse
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "launcher"))
import probe_uncharted as probe  # noqa: E402


def _load_launcher():
    loader = importlib.machinery.SourceFileLoader("uncharted_launcher_recomp_tests",
                                                  str(ROOT / "launcher" / "uncharted_launcher.pyw"))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads((ROOT / "recomplauncher.json").read_text(encoding="utf-8"))

    def test_manifest_declares_modern_game_input_and_start(self):
        self.assertEqual(self.manifest["format"], 1)
        self.assertEqual(self.manifest["repo"], "bc160201983/Uncharted-The-Nathan-Drake-Collection-PC-port")
        game, = self.manifest["inputs"]
        self.assertEqual(game["id"], "game")
        self.assertEqual(game["formats"], [{"type": "folder"}])
        self.assertEqual(game["check"]["file"], "eboot.bin")
        for title_id in ("CUSA02344", "CUSA02343", "CUSA02320"):
            self.assertIn(title_id, game["check"]["ids"])
        self.assertNotIn("game", self.manifest)  # deprecated top-level field is not used

    def test_prepare_and_start_invoke_real_probe_options(self):
        prepare = self.manifest["prepare"]
        start = self.manifest["start"]
        self.assertEqual(prepare["program"][0], "python/pythonw.exe")
        self.assertEqual(start["program"][0], "python/pythonw.exe")
        self.assertIn("python/python.exe", prepare["program"])
        self.assertIn("python/python.exe", start["program"])
        for entry in (prepare, start):
            self.assertIn("{install}/tools/probe_uncharted.py", entry["args"])
            self.assertIn("--game={input:game}", entry["args"])
        self.assertIn("--prepare", prepare["args"])
        self.assertIn("--boot", start["args"])
        self.assertEqual(start["args"][start["args"].index("--seconds") + 1], "0")
        self.assertIn("--collection-menu", start["args"])

    def test_data_paths_stay_under_data_folder(self):
        self.assertTrue(self.manifest["saves"])
        for path in self.manifest["saves"]:
            self.assertTrue(path.startswith("{data}/"), path)
        for place in self.manifest["folders"]["logs"]:
            self.assertTrue(place["path"].startswith("{data}/"), place["path"])
        self.assertIn("{data}/analysis/uncharted-user/savedata", self.manifest["saves"])

    def test_packaging_ships_manifest_at_zip_root(self):
        script = (ROOT / "tools" / "package_windows.sh").read_text(encoding="utf-8")
        self.assertIn('cp recomplauncher.json "$stage/recomplauncher.json"', script)
        self.assertIn('cp -f -- "$archive" dist/Uncharted-Windows-x64.zip', script)
        workflow = (ROOT / ".github" / "workflows" / "build-windows.yml").read_text(encoding="utf-8")
        self.assertIn("dist/Uncharted-Windows-x64.zip", workflow)
        self.assertNotIn("gh release upload $tag dist/Uncharted-windows.zip", workflow)


class PrepareModeTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.game = self.root / "CUSA02344"
        (self.game / "sce_sys").mkdir(parents=True)
        (self.game / "eboot.bin").write_bytes(b"fake")
        (self.game / "sce_sys" / "param.sfo").write_bytes(b"fake")
        (self.game / "big2-ps4_Shipping.elf").write_bytes(b"fake")
        (self.game / "big3-ps4_Shipping.elf").write_bytes(b"fake")
        self.data = self.root / "data"

    def args(self):
        return argparse.Namespace(game=self.game, analysis_root=None)

    def test_analysis_dir_uses_recomplauncher_data(self):
        with mock.patch.dict(os.environ, {"RECOMPLAUNCHER_DATA": str(self.data)}):
            self.assertEqual(probe.analysis_dir(), self.data / "analysis")
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("RECOMPLAUNCHER_DATA", None)
            self.assertEqual(probe.analysis_dir(), probe.ROOT / "analysis")

    def test_recomplauncher_views_stay_under_data_even_on_another_drive(self):
        other_drive = Path("Z:/Dumps/Uncharted/game")
        with mock.patch.dict(os.environ, {"RECOMPLAUNCHER_DATA": str(self.data)}):
            places = probe.view_places(other_drive)
        self.assertEqual(places, [self.data / "analysis" / "views"])
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("RECOMPLAUNCHER_DATA", None)
            places = probe.view_places(other_drive)
        self.assertEqual(places[0], other_drive.parent.parent / ".uncharted-views")
        self.assertEqual(places[-1], probe.ROOT / "analysis" / "views")

    def test_prepare_runs_all_games_with_progress_under_data(self):
        calls = []
        out = io.StringIO()
        with mock.patch.dict(os.environ, {"RECOMPLAUNCHER_DATA": str(self.data)}), \
                mock.patch.object(probe, "prepare_scripts",
                                  side_effect=lambda game, exe, path, capture=False: calls.append((game, exe, path))), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            code = probe.prepare_copy(self.args())
        self.assertEqual(code, 0)
        self.assertEqual([call[1] for call in calls],
                         ["eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"])
        self.assertTrue(all(call[0] == self.game.resolve() for call in calls))
        self.assertTrue(all(str(call[2]).startswith(str(self.data / "analysis")) for call in calls))
        text = out.getvalue()
        self.assertIn("progress 0.00 Preparing Drake's Fortune", text)
        self.assertIn("progress 0.33 Preparing Among Thieves", text)
        self.assertIn("progress 0.67 Preparing Drake's Deception", text)
        self.assertIn("progress 1.00 Game files ready", text)

    def test_prepare_rejects_folder_without_game_files(self):
        empty = self.root / "empty"
        empty.mkdir()
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = probe.prepare_copy(argparse.Namespace(game=empty, analysis_root=None))
        self.assertEqual(code, 1)
        self.assertIn("wrong-input game", err.getvalue())
        self.assertIn("eboot.bin", err.getvalue())

    def test_prepare_reports_last_script_error(self):
        def fail(game, exe, path, capture=False):
            if exe == "big2-ps4_Shipping.elf":
                raise probe.PrepareError("content.bin: bad executable")
        err = io.StringIO()
        with mock.patch.object(probe, "prepare_scripts", side_effect=fail), \
                contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = probe.prepare_copy(self.args())
        self.assertEqual(code, 1)
        self.assertIn("Could not prepare Among Thieves: content.bin: bad executable", err.getvalue())
        self.assertNotIn("wrong-input", err.getvalue())

    def test_partial_collection_dump_is_rejected_as_wrong_input(self):
        (self.game / "big3-ps4_Shipping.elf").unlink()
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            code = probe.prepare_copy(self.args())
        self.assertEqual(code, 1)
        self.assertIn("wrong-input game", err.getvalue())
        self.assertIn("big3-ps4_Shipping.elf", err.getvalue())

    def test_prepare_uses_boot_view_for_drive_without_links_and_cleans_up(self):
        update = self.root / "CUSA02344-patch"
        (update / "sce_sys").mkdir(parents=True)
        (update / "eboot.bin").write_bytes(b"fake-update")
        calls = []
        with mock.patch.dict(os.environ, {"UNCHARTED_TEST_OVERLAY": "1",
                                          "RECOMPLAUNCHER_DATA": str(self.data)}), \
                mock.patch.object(probe, "prepare_scripts",
                                  side_effect=lambda game, exe, path, capture=False: calls.append(game)):
            code = probe.prepare_copy(self.args())
        self.assertEqual(code, 0)
        self.assertTrue(calls)
        self.assertTrue(all(str(game).startswith(str(self.data / "analysis" / "views")) for game in calls))
        self.assertTrue((self.data / "analysis" / "views").is_dir())

    def test_prepare_cli_returns_one_for_wrong_folder(self):
        empty = self.root / "not-a-game"
        empty.mkdir()
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "probe_uncharted.py"),
                                 "--prepare", f"--game={empty}"], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 1)
        self.assertIn("wrong-input game", result.stderr)


class UpdaterOptOutTests(unittest.TestCase):
    def test_recomplauncher_environment_is_detected(self):
        launcher = _load_launcher()
        with mock.patch.dict(os.environ, {"RECOMPLAUNCHER": "1"}):
            self.assertTrue(launcher.managed_by_recomplauncher())
            with mock.patch.object(launcher.messagebox, "showinfo") as info:
                launcher.Launcher.check_updates(object(), manual=True)
            self.assertTrue(info.called)
            self.assertIn("RecompLauncher", info.call_args.args[1])
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("RECOMPLAUNCHER", None)
            self.assertFalse(launcher.managed_by_recomplauncher())

    def test_recomplauncher_data_moves_launcher_user_folder(self):
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.dict(os.environ, {"RECOMPLAUNCHER": "1", "RECOMPLAUNCHER_DATA": tmp}):
            launcher = _load_launcher()
            self.assertEqual(launcher.ANALYSIS_DIR, Path(tmp) / "analysis")
            self.assertEqual(launcher.USER_DIR, Path(tmp) / "analysis" / "uncharted-user")
            self.assertEqual(launcher.CONFIG_FILE, launcher.PORTABLE_CONFIG_FILE)
            self.assertEqual(launcher.CONFIG_FILE.parent, launcher.USER_DIR)

    def test_updater_accepts_new_and_legacy_release_assets(self):
        sys.path.insert(0, str(ROOT / "launcher"))
        import updater
        self.assertIn("Uncharted-Windows-x64.zip", updater.ASSETS)
        self.assertIn("Uncharted-windows.zip", updater.ASSETS)


if __name__ == "__main__":
    unittest.main()
