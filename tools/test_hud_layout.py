"""16:10 / aspect UI layout choices set by the launcher and probe."""
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

from probe_uncharted import hud_layout, hud_wide_aspect

ROOT = Path(__file__).resolve().parents[1]


def load_launcher():
    path = ROOT / "launcher" / "uncharted_launcher.pyw"
    if str(path.parent) not in sys.path:
        sys.path.insert(0, str(path.parent))
    loader = importlib.machinery.SourceFileLoader("uncharted_launcher_hud_test", str(path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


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
            self.assertIsNone(hud_layout("big2-ps4_Shipping.elf", 1280, 800))

    def test_ultrawide_supports_uncharted_2_and_3_only(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            for executable in ("big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertEqual(hud_layout(executable, 2560, 1080), "16:9")
            self.assertIsNone(hud_layout("eboot.bin", 2560, 1080))

    def test_wide_at_16_10_becomes_16_9_no_split(self):
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD": "wide"}, clear=True):
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertEqual(hud_layout(executable, 1280, 800), "16:9")
            for executable in ("big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertEqual(hud_layout(executable, 2560, 1080), "wide")
            self.assertIsNone(hud_layout("eboot.bin", 2560, 1080))

    def test_stretch_keeps_the_game_stretch_at_every_size(self):
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD": "stretch"}, clear=True):
            for executable in ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf"):
                self.assertIsNone(hud_layout(executable, 1280, 800))
                self.assertIsNone(hud_layout(executable, 2560, 1080))

    def test_per_game_environment_keeps_each_games_setting_across_a_collection_switch(self):
        # The launcher sets UNCHARTED_HUD_<GAME> for every game; the unsuffixed value is what a
        # probe run directly (or an older launcher) provides, as the fallback.
        env = {"UNCHARTED_HUD": "16:9",
               "UNCHARTED_HUD_U1": "16:9", "UNCHARTED_HUD_U2": "16:9",
               "UNCHARTED_HUD_U3": "wide",
               "UNCHARTED_HUD_WIDE_ASPECT_U2": "21:9",
               "UNCHARTED_HUD_WIDE_ASPECT_U3": "32:9"}
        with mock.patch.dict(os.environ, env, clear=True):
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 2560, 1080), "16:9")
            # The Collection menu moved from Uncharted 2 to Uncharted 3 in the same process:
            # Uncharted 2's 16:9 must not leak into Uncharted 3's Wide.
            self.assertEqual(hud_layout("big3-ps4_Shipping.elf", 2560, 1080), "wide")
            self.assertEqual(hud_wide_aspect("big2-ps4_Shipping.elf"), "21:9")
            self.assertEqual(hud_wide_aspect("big3-ps4_Shipping.elf"), "32:9")
        # Drake's Fortune's own Stretched opt-out at 16:10 does not affect the other games.
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD_U1": "stretch"}, clear=True):
            self.assertIsNone(hud_layout("eboot.bin", 1280, 800))
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 1280, 800), "16:9")
            self.assertEqual(hud_layout("big3-ps4_Shipping.elf", 1280, 800), "16:9")
        with mock.patch.dict(os.environ, {"UNCHARTED_HUD": "wide"}, clear=True):
            self.assertEqual(hud_layout("big2-ps4_Shipping.elf", 2560, 1080), "wide")
            self.assertEqual(hud_layout("big3-ps4_Shipping.elf", 2560, 1080), "wide")
            self.assertIsNone(hud_wide_aspect("big2-ps4_Shipping.elf"))


class LauncherHudSettingsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.launcher = load_launcher()

    def read_config(self, data):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "launcher.json"
            path.write_text(json.dumps(data), encoding="utf-8")
            with mock.patch.object(self.launcher, "CONFIG_FILE", path), \
                    mock.patch.object(self.launcher, "PREFIX_CONFIG_FILE", path):
                return self.launcher.read_config()

    def test_all_games_keep_their_hud_options_visible(self):
        # Drake's Fortune has the 16:10 fitting too (including its Stretched opt-out), so its HUD
        # rows must not be hidden like the original ultrawide-only patch did.
        self.assertEqual(set(self.launcher.HUD_LAYOUT_GAMES), {"u1", "u2", "u3"})
        self.assertIn("hud", self.launcher.GAME_SETTING_DEFAULTS)
        self.assertIn("hud_wide_aspect", self.launcher.GAME_SETTING_DEFAULTS)

    def test_old_global_hud_keys_start_every_game_and_are_removed(self):
        config = self.read_config({
            "version": 10, "game": "u2", "hud": "wide", "hud_wide_aspect": "21:9",
            "games": {"u1": {}, "u2": {"hud": "stretch"}, "u3": {}},
        })
        self.assertNotIn("hud", config)
        self.assertNotIn("hud_wide_aspect", config)
        self.assertEqual(config["games"]["u1"]["hud"], "wide")
        self.assertEqual(config["games"]["u2"]["hud"], "stretch")  # its own value wins
        self.assertEqual(config["games"]["u3"]["hud"], "wide")
        for key in ("u1", "u2", "u3"):
            self.assertEqual(config["games"][key]["hud_wide_aspect"], "21:9")

    def test_invalid_hud_values_fall_back_alone(self):
        config = self.read_config({
            "version": 10, "game": "u1", "hud": "bogus", "hud_wide_aspect": "4:3",
            "games": {"u2": {"hud": "wide", "hud_wide_aspect": "32:9"}, "u3": {"hud": 7}},
        })
        for key in ("u1", "u2", "u3"):
            self.assertEqual(config["games"][key]["hud_wide_aspect"],
                             "32:9" if key == "u2" else "screen")
        self.assertEqual(config["games"]["u1"]["hud"], "16:9")
        self.assertEqual(config["games"]["u2"]["hud"], "wide")
        self.assertEqual(config["games"]["u3"]["hud"], "16:9")

    def test_launch_environment_uses_each_games_own_values(self):
        config = {"games": {"u1": {"hud": "16:9", "hud_wide_aspect": "screen"},
                            "u2": {"hud": "wide"},
                            "u3": {}}}
        self.assertEqual(self.launcher.hud_launch_settings(config, "u1"), ("16:9", "screen"))
        self.assertEqual(self.launcher.hud_launch_settings(config, "u2"), ("wide", "screen"))
        self.assertEqual(self.launcher.hud_launch_settings(config, "u3"), ("16:9", "screen"))
        # A config that was not migrated still falls back to the old global value.
        legacy = {"hud": "stretch", "hud_wide_aspect": "21:9", "games": {"u2": {}}}
        self.assertEqual(self.launcher.hud_launch_settings(legacy, "u2"), ("stretch", "21:9"))


if __name__ == "__main__":
    unittest.main()
