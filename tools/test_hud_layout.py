"""16:10 / aspect UI layout choices set by the launcher and probe."""
import os
import unittest
from unittest import mock

from probe_uncharted import hud_layout


class HudLayoutTests(unittest.TestCase):
    def test_16_10_enables_ui_fit_for_all_games(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertEqual(hud_layout(executable, 1280, 800), "16:9")

    def test_16_9_and_stretch_leave_ui_alone(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertIsNone(hud_layout(executable, 1920, 1080))
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 1280, 800), "16:9")
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD": "stretch"}, clear=True):
            # Stretched keeps the game's own vertical stretch at 16:10 for every game.
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertIsNone(hud_layout(executable, 1280, 800))

    def test_ultrawide_requires_uncharted_2(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 2560, 1080), "16:9")
            self.assertIsNone(hud_layout("big3-ps4_Shipping.elf", 2560, 1080))
            self.assertIsNone(hud_layout("eboot.bin", 2560, 1080))

    def test_wide_at_16_10_becomes_16_9_no_split(self):
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD": "wide"}, clear=True):
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertEqual(hud_layout(executable, 1280, 800), "16:9")
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 2560, 1080), "wide")
            self.assertIsNone(hud_layout("big3-ps4_Shipping.elf", 2560, 1080))
            self.assertIsNone(hud_layout("eboot.bin", 2560, 1080))


if __name__ == "__main__":
    unittest.main()
