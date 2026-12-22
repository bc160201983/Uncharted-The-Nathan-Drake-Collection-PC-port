"""Checks for the missing-data guard and merged Steam buttons."""
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "gow3_pc" / "scripts"))
import game_folder  # noqa: E402


class MissingDataTests(unittest.TestCase):
    @staticmethod
    def make_tree(root, name):
        tree = root / name
        (tree / "build" / "main").mkdir(parents=True)
        (tree / "data.psarc").write_bytes(b"data")
        (tree / "build" / "main" / "bin.psarc").write_bytes(b"bin")

    def test_separate_game_folder_names_the_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.make_tree(root, "u3data")
            problem = game_folder.missing_game_data(root, "big2-ps4_Shipping.elf")
            self.assertIsNotNone(problem)
            self.assertIn("u3data", problem)
            self.assertIn("u2data", problem)
            self.assertIn("Uncharted 2", problem)
            self.assertIsNone(game_folder.missing_game_data(root, "big3-ps4_Shipping.elf"))
            self.assertIn("u1data", game_folder.missing_game_data(root, "eboot.bin"))
            self.assertIsNone(game_folder.missing_game_data(root, "something-else"))

    def test_empty_folder_reports_missing_data_tree(self):
        with tempfile.TemporaryDirectory() as tmp:
            problem = game_folder.missing_game_data(tmp, "big2-ps4_Shipping.elf")
            self.assertIn("missing u2data", problem)
            self.assertIn("Uncharted 2", problem)

    def test_empty_u1data_tree_is_reported_as_incomplete(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "u1data").mkdir()
            problem = game_folder.missing_game_data(root, "eboot.bin")
            self.assertIsNotNone(problem)
            self.assertIn("u1data", problem)
            self.assertIn("incomplete", problem)
            self.assertIn("data.psarc", problem)
            self.make_tree(root, "u1data")
            self.assertIsNone(game_folder.missing_game_data(root, "eboot.bin"))

    def test_missing_data_crash_log_is_recognised_for_all_games(self):
        for exe, tree, title in (
            ("eboot.bin", "u1data", "Drake's Fortune"),
            ("big2-ps4_Shipping.elf", "u2data", "Among Thieves"),
            ("big3-ps4_Shipping.elf", "u3data", "Drake's Deception"),
        ):
            log = (f"Runtime: open(/app0/{tree}/build/main/bin/shaders/src/files.json) -> not found\n"
                   "*** ASSERTION: root\n"
                   "***      File: ndlib\\render\\ingame-shaders.cpp\n"
                   "***      Line: 48\n")
            message = game_folder.missing_data_crash(log, exe)
            self.assertIsNotNone(message)
            self.assertIn(title, message)
            self.assertIn(tree, message)
            self.assertIn("missing or incomplete", message)

    def test_optional_missing_files_or_unrelated_asserts_are_not_data_crashes(self):
        optional = ("Runtime: open(/app0/u2data/build/main/effect1/optional.bin) -> not found\n"
                    "Frame stats: 60.0 FPS\n")
        self.assertIsNone(game_folder.missing_data_crash(optional, "big2-ps4_Shipping.elf"))
        gpu_assert = ("Runtime: open(/app0/u3data/build/main/effect1/optional.bin) -> not found\n"
                      "GPU [Debug] <Critical> vk_runtime.cpp:457 CopyImageWithBuffer: Assertion Failed!\n"
                      "STOP: GPU library assertion failed\n")
        self.assertIsNone(game_folder.missing_data_crash(gpu_assert, "big3-ps4_Shipping.elf"))
        wrong_tree = ("Runtime: open(/app0/u2data/build/main/bin/shaders/src/files.json) -> not found\n"
                      "*** ASSERTION: root\n***      File: ndlib\\render\\ingame-shaders.cpp\n")
        self.assertIsNone(game_folder.missing_data_crash(wrong_tree, "big3-ps4_Shipping.elf"))

    def test_probe_and_launcher_check_before_starting(self):
        probe = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertIn("problem = missing_game_data(app0 or game, executable)", probe)
        self.assertIn("from game_folder import missing_data_crash", probe)
        self.assertIn('result["missing_game_data"] = missing_message', probe)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn("problem = missing_game_data(self.game_dir(), game[\"exe\"])", launcher)
        self.assertIn('messagebox.showerror(APP_TITLE, "Cannot start this game:', launcher)
        self.assertIn("data_problem = missing_data_crash(text, game.get(\"exe\"))", launcher)
        self.assertIn('missing_data = bool(reason) and reason.startswith("Missing game data:")', launcher)

    def test_steam_buttons_are_merged_under_one_heading(self):
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertNotIn("Add games to Steam", launcher)
        self.assertNotIn("STEAM - ADD ONE GAME", launcher)
        self.assertIn('section("STEAM", (', launcher)
        for label in ("Add to Steam", "Add Drake's Fortune", "Add Among Thieves", "Add Drake's Deception"):
            self.assertIn(label, launcher)


if __name__ == "__main__":
    unittest.main()
