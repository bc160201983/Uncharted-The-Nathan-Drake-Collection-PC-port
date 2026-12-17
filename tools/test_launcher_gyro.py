"""Launcher gyro controls: option ranges, settings round-trip and disabled sub-controls.

No window, game or user settings file is touched (only temporary in-memory dictionaries).
Run: python tools/test_launcher_gyro.py
"""
import importlib.util
import re
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
LAUNCHER_DIR = ROOT / "launcher"
sys.path.insert(0, str(LAUNCHER_DIR))


def load_launcher():
    path = LAUNCHER_DIR / "uncharted_launcher.pyw"
    spec = importlib.util.spec_from_file_location("uncharted_launcher_gyro_test", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def header_constant(header, name, kind=float):
    if kind is float:
        match = re.search(rf"\b{name}\s*=\s*([0-9.]+)f\b", header)
    else:
        match = re.search(rf"\b{name}\s*=\s*([0-9]+)\b", header)
    assert match, name
    return kind(match.group(1))


class FakeWidget:
    def __init__(self):
        self.enabled = None

    def set_enabled(self, enabled):
        self.enabled = enabled


class FakeLabel:
    def __init__(self):
        self.fg = None

    def config(self, **kwargs):
        self.fg = kwargs.get("fg")


class GyroLauncherTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.m = load_launcher()
        cls.header = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_settings.h").read_text(
            encoding="utf-8-sig")

    def test_option_ranges_match_shared_settings_and_overlay(self):
        m = self.m
        ends = lambda options: (float(options[0][0]), float(options[-1][0]))
        self.assertEqual(ends(m.GYRO_SENSITIVITIES),
                         (header_constant(self.header, "GyroSensMin"),
                          header_constant(self.header, "GyroSensMax")))
        self.assertEqual(ends(m.GYRO_VERTICAL_FACTORS),
                         (header_constant(self.header, "GyroVerticalMin"),
                          header_constant(self.header, "GyroVerticalMax")))
        self.assertEqual(ends(m.GYRO_SMOOTHING),
                         (0.0, header_constant(self.header, "GyroSmoothingMax")))
        # The file stores the threshold in rad/s rounded to 3 decimals for display in deg/s.
        self.assertAlmostEqual(ends(m.GYRO_DEADZONES)[1],
                               header_constant(self.header, "GyroDeadzoneMax"), delta=0.001)
        self.assertEqual((m.GYRO_SENSITIVITIES[0][1], m.GYRO_SENSITIVITIES[-1][1]), ("25%", "500%"))
        self.assertEqual((m.GYRO_VERTICAL_FACTORS[0][1], m.GYRO_VERTICAL_FACTORS[-1][1]),
                         ("25%", "300%"))
        self.assertEqual((m.GYRO_SMOOTHING[0][1], m.GYRO_SMOOTHING[-1][1]), ("Off", "90%"))
        self.assertEqual((m.GYRO_DEADZONES[0][1], m.GYRO_DEADZONES[-1][1]), ("Off", "30°/s"))
        # The overlay's slider bounds come from these shared constants; its labels are percent
        # for sensitivity/up-down/smoothing and deg/s for the noise threshold.
        self.assertEqual(header_constant(self.header, "GyroSensMaxPercent", int), 500)
        self.assertEqual(header_constant(self.header, "GyroVerticalMaxPercent", int), 300)
        self.assertEqual(header_constant(self.header, "GyroDeadzoneMaxDegPerSec", int), 30)
        self.assertEqual(header_constant(self.header, "GyroSmoothingMaxPercent", int), 90)

    def test_defaults_and_round_trip(self):
        m = self.m
        defaults = dict(m.GAME_SETTING_DEFAULTS)
        ini = m.controls_to_ini(defaults)
        self.assertNotIn("gyro_activation", ini)
        self.assertEqual(ini["gyro"], "0")
        self.assertEqual(ini["gyro_sens"], "1.0")
        self.assertEqual(ini["gyro_vertical"], "1.0")
        self.assertEqual(ini["gyro_invert"], "0")
        self.assertEqual(ini["gyro_deadzone"], "0.035")
        self.assertEqual(ini["gyro_smoothing"], "0.2")
        settings = dict(defaults, gyro=True, gyro_sens="5.0", gyro_vertical="3.0", gyro_invert=True,
                        gyro_deadzone="0.524", gyro_smoothing="0.9")
        ini = m.controls_to_ini(settings)
        keys = ("gyro", "gyro_sens", "gyro_vertical", "gyro_invert", "gyro_deadzone",
                "gyro_smoothing", "key_map", "mouse_map", "pad_map")
        loaded = {key: ini[key] for key in keys}
        loaded["gyro_activation"] = "always"  # an older config key
        out = {}
        self.assertTrue(m.controls_from_ini(loaded, out))
        self.assertNotIn("gyro_activation", out)
        for key in ("gyro", "gyro_sens", "gyro_vertical", "gyro_invert", "gyro_deadzone",
                    "gyro_smoothing"):
            self.assertEqual(out[key], settings[key], key)

    def test_out_of_range_values_clamp_and_display(self):
        m = self.m
        base = dict(m.GAME_SETTING_DEFAULTS)
        out = m.controls_to_ini(dict(base, gyro_sens="9", gyro_vertical="9", gyro_deadzone="9",
                                     gyro_smoothing="9"))
        self.assertEqual((out["gyro_sens"], out["gyro_vertical"], out["gyro_deadzone"],
                          out["gyro_smoothing"]), ("5.0", "3.0", "0.524", "0.9"))
        loaded = {key: out[key] for key in ("gyro", "gyro_sens", "gyro_vertical", "gyro_deadzone",
                                            "gyro_smoothing", "key_map", "mouse_map", "pad_map")}
        settings = {}
        self.assertTrue(m.controls_from_ini(loaded, settings))
        self.assertEqual((settings["gyro_sens"], settings["gyro_vertical"],
                          settings["gyro_deadzone"], settings["gyro_smoothing"]),
                         ("5.0", "3.0", "0.524", "0.9"))
        self.assertEqual(m.gyro_value("0.01", "gyro_sens"), "0.25")
        self.assertEqual(m.gyro_value("0.01", "gyro_vertical"), "0.25")
        self.assertEqual(m.gyro_value("-1", "gyro_deadzone"), "0.035")
        self.assertEqual(m.gyro_value("nan", "gyro_smoothing"), "0.2")

    def test_subcontrols_disabled_while_gyro_is_off(self):
        m = self.m
        launcher = object.__new__(m.Launcher)
        launcher.widgets = {key: FakeWidget() for key in
                            ("gyro_sens", "gyro_vertical", "gyro_invert", "gyro_deadzone",
                             "gyro_smoothing")}
        launcher.gyro_option_labels = [FakeLabel(), FakeLabel()]
        launcher.set_gyro_controls_enabled(False)
        for widget in launcher.widgets.values():
            self.assertIs(widget.enabled, False)
        for label in launcher.gyro_option_labels:
            self.assertEqual(label.fg, m.MUTED)
        launcher.set_gyro_controls_enabled(True)
        for widget in launcher.widgets.values():
            self.assertIs(widget.enabled, True)
        for label in launcher.gyro_option_labels:
            self.assertEqual(label.fg, m.TEXT)


if __name__ == "__main__":
    unittest.main()
