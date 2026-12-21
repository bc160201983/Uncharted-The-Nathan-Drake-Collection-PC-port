from paths import ROOT  # noqa: F401  (puts scripts/ on the path)
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import game_folder


def write(path, content=""):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content if isinstance(content, bytes) else content.encode())


class GameFolderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root, True)
        self.game = self.root / "CUSA01399"
        write(self.game / "eboot.bin", "eboot")
        write(self.game / "sce_sys/param.sfo", "sfo")
        self.update = self.root / "CUSA01399-patch"
        write(self.update / "eboot.bin", "update eboot")

    # -- what a folder is -------------------------------------------------------------------
    def test_the_game_needs_eboot_and_param_sfo(self):
        self.assertTrue(game_folder.is_game_dir(self.game))
        self.assertFalse(game_folder.is_game_dir(self.update))  # an update has no param.sfo
        self.assertFalse(game_folder.is_game_dir(self.game / "eboot.bin"))

    def test_an_update_needs_eboot_and_sce_sys_only(self):
        self.assertFalse(game_folder.is_update_dir(self.update))
        (self.update / "sce_sys").mkdir()
        self.assertTrue(game_folder.is_update_dir(self.update))
        self.assertFalse(game_folder.is_update_dir(self.game / "eboot.bin"))

    # -- finding it next to the game ---------------------------------------------------------
    def test_the_update_is_found_with_or_without_uroot(self):
        (self.update / "sce_sys").mkdir()
        self.assertEqual(game_folder.find_update(self.game), self.update.resolve())
        uroot = self.root / "OTHER-PATCH/uroot"
        write(uroot / "eboot.bin", "x")
        (uroot / "sce_sys").mkdir()
        self.assertEqual(game_folder.find_update(self.game / "uroot"),
                         (self.root / "CUSA01399-patch").resolve())

    def test_an_explicit_update_or_none(self):
        (self.update / "sce_sys").mkdir()
        self.assertEqual(game_folder.find_update(self.game, str(self.update)), self.update.resolve())
        self.assertIsNone(game_folder.find_update(self.game, "0"))
        self.assertIsNone(game_folder.find_update(self.game, str(self.root / "missing")))

    # -- which version -----------------------------------------------------------------------
    def test_param_sfo_decides_when_the_executables_agree(self):
        with mock.patch("patches.game_sfo", return_value={"APP_VER": "01.02"}):
            self.assertEqual(game_folder.app_version(self.game), "01.02")

    def test_the_executables_win_when_param_sfo_is_wrong(self):
        code = b"x" * 32 + game_folder.UPDATE_102_CODE + b"y" * 32
        write(self.game / "big2-ps4_Shipping.elf", code)
        with mock.patch("patches.game_sfo", return_value={"APP_VER": "01.00"}):
            self.assertEqual(game_folder.app_version(self.game), "01.02")
        old = b"x" * 32 + game_folder.UPDATE_100_CODE + b"y" * 32
        write(self.game / "big2-ps4_Shipping.elf", old)
        with mock.patch("patches.game_sfo", return_value={"APP_VER": "01.02"}):
            self.assertEqual(game_folder.app_version(self.game), "01.00")

    def test_a_folder_without_param_sfo_falls_back_to_the_executables(self):
        # #322/#7: a real 1.02 extracted without sce_sys/param.sfo must still report 1.02.
        write(self.game / "big2-ps4_Shipping.elf", game_folder.UPDATE_102_CODE)
        with mock.patch("patches.game_sfo", return_value={}):
            self.assertEqual(game_folder.app_version(self.game), "01.02")
            self.assertEqual(game_folder.app_version(self.game, fallback="01.00"), "01.02")
            self.assertIsNone(game_folder.app_version(self.root / "empty"))
            self.assertEqual(game_folder.app_version(self.root / "empty", fallback="01.00"), "01.00")


if __name__ == "__main__":
    unittest.main()
