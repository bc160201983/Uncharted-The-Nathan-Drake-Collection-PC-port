"""Launcher Quality presets now use temporal upscaling instead of native lower resolutions."""
import importlib.machinery
import importlib.util
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))

_loader = importlib.machinery.SourceFileLoader(
    "uncharted_launcher_preset_tests",
    str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)
display = launcher.display


class PresetDefinitionTests(unittest.TestCase):
    def test_presets_render_below_the_output_with_quality_upscaling(self):
        expected = {
            # preset: (output, launcher quality preset, upscaler choice, draws)
            "low": ("1920x1080", "performance", "fsr1", "960x540"),
            "medium": ("1920x1080", "quality", "fsr3", "1280x720"),
            "high": ("2560x1440", "quality", "fsr3", "1712x960"),
            "ultra": ("3840x2160", "quality", "fsr3", "2560x1440"),
        }
        for name, (output, quality, upscaler, draws) in expected.items():
            with self.subTest(preset=name):
                preset = launcher.PRESETS[name]
                self.assertEqual(preset["resolution"], output)
                self.assertEqual(preset["upscale"], quality)
                self.assertEqual(display.unified_choice(preset["values"]), upscaler)
                self.assertEqual(preset["values"]["fsr1"], "1" if name == "low" else "0")
                settings = {"resolution": output, "aspect": "16:9", "upscale": quality}
                self.assertEqual(launcher.game_sizes(settings, upscaler), (draws, output))
                self.assertEqual(display.upscale_preset_value(quality),
                                 preset_quality_value(quality))

    def test_presets_no_longer_render_the_output_resolution_natively(self):
        for name in ("medium", "high", "ultra"):
            with self.subTest(preset=name):
                preset = launcher.PRESETS[name]
                self.assertNotEqual(preset["upscale"], "off")
                self.assertNotEqual(preset["values"]["upscaler"], "off")
                settings = {"resolution": preset["resolution"], "aspect": "16:9",
                            "upscale": preset["upscale"]}
                render, output = launcher.game_sizes(settings, preset["values"]["upscaler"])
                self.assertNotEqual(render, output)

    def test_preferred_temporal_upscaler_follows_the_graphics_card(self):
        cases = (
            ("NVIDIA GeForce RTX 5080", "dlss"),
            ("NVIDIA GeForce RTX 4060 Laptop GPU", "dlss"),
            ("NVIDIA GeForce GTX 1660 SUPER", "fsr3"),
            ("AMD Radeon RX 9070 XT", "fsr4"),
            ("AMD Radeon RX 9060 XT", "fsr4"),
            ("AMD Radeon RX 7900 XTX", "fsr4"),
            ("AMD Radeon RX 6800 XT", "fsr4"),
            ("AMD Radeon RX 580", "fsr3"),
            ("Intel(R) Arc(TM) B580 Graphics", "xess"),
            ("Intel(R) Arc(TM) A770 Graphics", "xess"),
            ("Intel(R) Iris(R) Xe Graphics", "fsr3"),
            ("AMD Radeon 890M", "fsr4"),
            ("AMD Radeon(TM) 860M Graphics", "fsr4lite"),
            ("AMD Radeon 610M", "fsr3"),
            ("", "fsr3"),
        )
        for gpu, expected in cases:
            with self.subTest(gpu=gpu):
                self.assertEqual(launcher.preferred_temporal_upscaler(gpu), expected)
                self.assertIn(expected, launcher.TEMPORAL_UPSCALERS)

    def test_new_install_medium_default_uses_quality_upscaling(self):
        self.assertEqual(launcher.GAME_SETTING_DEFAULTS["preset"], "medium")
        self.assertEqual(launcher.GAME_SETTING_DEFAULTS["resolution"], "1920x1080")
        self.assertEqual(launcher.GAME_SETTING_DEFAULTS["upscale"], "quality")
        self.assertEqual(launcher.new_game_ini_upscaling("NVIDIA GeForce RTX 4070", "quality"),
                         {"upscaler": "dlss", "fsr1": "0"})
        self.assertEqual(launcher.new_game_ini_upscaling("AMD Radeon RX 9070 XT", "quality"),
                         {"upscaler": "fsr4", "fsr1": "0"})
        self.assertEqual(launcher.new_game_ini_upscaling("Intel(R) Arc(TM) B580 Graphics", "quality"),
                         {"upscaler": "xess", "fsr1": "0"})
        # Native settings and FSR 1/low get no temporal provider override.
        self.assertEqual(launcher.new_game_ini_upscaling("NVIDIA GeForce RTX 4070", "off"), {})
        self.assertEqual(launcher.new_game_ini_upscaling("NVIDIA GeForce RTX 4070", "performance"), {})


def preset_quality_value(choice):
    return display.UPSCALE_PRESET_VALUES[choice]


class ApplyPresetTests(unittest.TestCase):
    class UiStub:
        def __init__(self, gpu):
            self.gpu_name = gpu
            self.config = {}
            self.ini = dict(launcher.INI_DEFAULTS)
            self.settings = {}
            self.widgets = {}

        def game_settings(self):
            return self.settings

        def sync_sharpening(self):
            pass

        def write_config(self, config):
            pass

        def save_ini(self, updates):
            self.ini.update(updates)

        def refresh_render_size(self):
            pass

        def redraw_presets(self):
            pass

        def update_fps_note(self):
            pass

    def apply(self, gpu, name):
        ui = self.UiStub(gpu)
        launcher.Launcher.apply_preset(ui, name)
        return ui

    def test_applying_temporal_presets_sets_the_cards_provider_and_quality(self):
        cases = (
            ("NVIDIA GeForce RTX 4070 Ti SUPER", "medium", "dlss", "1920x1080", "1",
             "1280x720"),
            ("AMD Radeon RX 9070 XT", "high", "fsr4", "2560x1440", "1", "1712x960"),
            ("Intel(R) Arc(TM) B580 Graphics", "ultra", "xess", "3840x2160", "1",
             "2560x1440"),
            ("AMD Radeon RX 7900 XTX", "medium", "fsr4", "1920x1080", "1",
             "1280x720"),
            ("NVIDIA GeForce GTX 1660 SUPER", "medium", "fsr3", "1920x1080", "1",
             "1280x720"),
        )
        for gpu, name, provider, output, preset_value, draws in cases:
            with self.subTest(gpu=gpu, preset=name):
                ui = self.apply(gpu, name)
                self.assertEqual(ui.ini["upscaler"], provider)
                self.assertEqual(ui.ini["fsr1"], "0")
                self.assertEqual(ui.ini["preset"], preset_value)
                self.assertEqual(ui.settings["resolution"], output)
                self.assertEqual(ui.settings["upscale"], "quality")
                self.assertEqual(ui.settings["preset"], name)
                self.assertEqual(display.unified_choice(ui.ini), provider)
                render, target = launcher.game_sizes(ui.settings, display.unified_choice(ui.ini))
                self.assertEqual((render, target), (draws, output))

    def test_low_and_igpu_turn_temporal_upscaling_off(self):
        ui = self.apply("NVIDIA GeForce RTX 4070 Ti SUPER", "medium")
        self.assertEqual(display.unified_choice(ui.ini), "dlss")
        launcher.Launcher.apply_preset(ui, "low")
        self.assertEqual(ui.ini["upscaler"], "off")
        self.assertEqual(ui.ini["fsr1"], "1")
        self.assertEqual(ui.ini["preset"], "3")
        self.assertEqual(ui.settings["resolution"], "1920x1080")
        self.assertEqual(ui.settings["upscale"], "performance")
        self.assertEqual(display.unified_choice(ui.ini), "fsr1")
        ui2 = self.apply("NVIDIA GeForce RTX 4070 Ti SUPER", "high")
        launcher.Launcher.apply_preset(ui2, "igpu")
        self.assertEqual(ui2.ini["upscaler"], "off")
        self.assertEqual(ui2.ini["fsr1"], "1")
        self.assertEqual(display.unified_choice(ui2.ini), "fsr1")


class PresetMigrationTests(unittest.TestCase):
    def test_canonical_old_presets_move_to_upscaling_without_touching_custom_settings(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            old = {name: getattr(launcher, name) for name in
                   ("ROOT", "USER_DIR", "INI_FILE", "CONFIG_FILE", "PREFIX_CONFIG_FILE",
                    "PORTABLE_CONFIG_FILE")}
            try:
                launcher.ROOT = tmp / "port"
                launcher.USER_DIR = tmp / "port" / "analysis" / "uncharted-user"
                launcher.USER_DIR.mkdir(parents=True)
                launcher.INI_FILE = launcher.USER_DIR / "probe.ini"
                launcher.CONFIG_FILE = tmp / "launcher.json"
                launcher.PREFIX_CONFIG_FILE = launcher.CONFIG_FILE
                launcher.PORTABLE_CONFIG_FILE = tmp / "portable.json"
                entries = {
                    "u1": {"preset": "medium", "resolution": "1920x1080", "upscale": "off"},
                    "u2": {"preset": "high", "resolution": "2560x1440", "upscale": "off"},
                    "u3": {"preset": "low", "resolution": "1920x1080", "upscale": "performance"},
                }
                launcher.CONFIG_FILE.write_text(json.dumps(
                    {"version": 10, "game": "u1", "games": entries}), encoding="utf-8")
                (launcher.USER_DIR / "probe-u1.ini").write_text(
                    "preset=0\nupscaler=off\nfsr1=0\nrcas_strength=75\n", encoding="utf-8")
                # A custom upscaler in the old Medium preset is not a canonical old recipe.
                (launcher.USER_DIR / "probe-u2.ini").write_text(
                    "preset=0\nupscaler=dlss\nfsr1=0\nsharpen=1\n", encoding="utf-8")
                config = launcher.read_config()
                self.assertEqual(config["version"], 11)
                u1 = config["games"]["u1"]
                self.assertEqual((u1["resolution"], u1["upscale"]), ("1920x1080", "quality"))
                u1_ini = launcher.read_ini("u1")
                self.assertEqual((u1_ini["upscaler"], u1_ini["fsr1"], u1_ini["preset"]),
                                 ("fsr3", "0", "1"))
                # u2 is customized and has no settings file migration; its DLSS choice survives.
                self.assertEqual(config["games"]["u2"]["upscale"], "off")
                self.assertEqual(launcher.read_ini("u2")["upscaler"], "dlss")
                # u3 had no runtime ini yet: selection moves to the current Low recipe and the
                # first Play writes its FSR 1 provider.
                self.assertEqual(config["games"]["u3"]["upscale"], "performance")
                self.assertFalse((launcher.USER_DIR / "probe-u3.ini").exists())
            finally:
                for name, value in old.items():
                    setattr(launcher, name, value)


if __name__ == "__main__":
    unittest.main()
