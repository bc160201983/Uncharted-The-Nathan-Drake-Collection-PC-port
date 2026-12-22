"""Checks for the missing-data guard and merged Steam buttons."""
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "gow3_pc" / "scripts"))
import game_folder  # noqa: E402


class MissingDataTests(unittest.TestCase):
    def test_separate_game_folder_names_the_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "u3data").mkdir()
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

    def test_probe_and_launcher_check_before_starting(self):
        probe = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertIn("problem = missing_game_data(app0 or game, executable)", probe)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn("problem = missing_game_data(self.game_dir(), game[\"exe\"])", launcher)
        self.assertIn('messagebox.showerror(APP_TITLE, "Cannot start this game:', launcher)

    def test_steam_buttons_are_merged_under_one_heading(self):
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertNotIn("Add games to Steam", launcher)
        self.assertNotIn("STEAM - ADD ONE GAME", launcher)
        self.assertIn('section("STEAM", (', launcher)
        for label in ("Add to Steam", "Add Drake's Fortune", "Add Among Thieves", "Add Drake's Deception"):
            self.assertIn(label, launcher)


if __name__ == "__main__":
    unittest.main()
