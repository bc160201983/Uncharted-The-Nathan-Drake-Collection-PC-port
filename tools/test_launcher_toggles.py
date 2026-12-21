"""Launcher rows and env/ini mapping for the hardening toggles, plus the live trophy-names switch.

Covers: shader optimization toggles (defaults, CONST_UBO dependency, persistence), the water
ripple patch, crash reports/minidumps, bounded pipeline binaries, the parallel warm-up choice
(including old bool configs), and the launcher/runtime wiring of trophy_names. Tests call the
launcher's own helpers (read_config/write_config, read_ini/write_ini, hardening_env) and toggle
the real headless-Tk rows; no game is launched and no real settings file is touched.

Run: python tools/test_launcher_toggles.py
"""
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import time
import tkinter as tk
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "launcher"))
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402

_loader = importlib.machinery.SourceFileLoader("uncharted_launcher_toggle_tests",
                                               str(ROOT / "launcher" / "uncharted_launcher.pyw"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
launcher = importlib.util.module_from_spec(_spec)
_loader.exec_module(launcher)

TOGGLE_DEFAULTS = {
    "shader_flatbuf_ubo": False,
    "shader_const_ubo": False,
    "shader_fs_contract": False,
    "shader_relaxed_float": False,
    "crash_reports": True,
    "crash_minidumps": False,
    "pipeline_binaries": False,
}
# The environment variables each optional launcher toggle owns.
TOGGLE_ENV = {
    "shader_flatbuf_ubo": "GOW3_FLATBUF_UBO",
    "shader_const_ubo": "GOW3_CONST_UBO",
    "shader_fs_contract": "GOW3_FS_CONTRACT",
    "shader_relaxed_float": "GOW3_RELAXED_FLOAT",
    "crash_reports": "GOW3_CRASH_REPORT",
    "crash_minidumps": "GOW3_CRASH_DUMP",
    "pipeline_binaries": "GOW3_PIPELINE_BINARIES",
}
# Safe performance/visual fixes have no launcher option and are always forced on.
FIXED_ON = {
    "GOW3_EARLY_FRAGMENT_TESTS": "1",
    "GOW3_NAN_GUARD": "1",
    "GOW3_MOVREL_WINDOW": "1",
    "GOW3_AO_CENTER_TEXEL": "1",
    "GOW3_JITTER_VIEWPORT_PAD": "1",
    "GOW3_COPY_FAMILY": "1",
    "UNCHARTED_WATER_RIPPLE_DT": "1",
}
REMOVED_OPTIONS = ("shader_early_fragment_tests", "shader_nan_guard",
                   "shader_movrel_window", "shader_ao_center_texel", "jitter_viewport_pad",
                   "copy_family", "water_ripple_dt")
EXECUTABLES = ("eboot.bin", "big2-ps4_Shipping.elf", "big3-ps4_Shipping.elf")


class ToggleDefaultsAndMappingTests(unittest.TestCase):
    def test_launcher_defaults_match_the_supported_defaults(self):
        for key, default in TOGGLE_DEFAULTS.items():
            with self.subTest(key=key):
                self.assertIn(key, launcher.LAUNCHER_DEFAULTS)
                self.assertIs(launcher.LAUNCHER_DEFAULTS[key], default)
                self.assertEqual(launcher.HARDENING_TOGGLES[key], (TOGGLE_ENV[key], default))
        self.assertEqual(launcher.LAUNCHER_DEFAULTS["parallel_warmup"], "off")
        self.assertEqual(launcher.INI_DEFAULTS["trophy_names"], "1")
        self.assertEqual(set(TOGGLE_ENV), set(TOGGLE_DEFAULTS))

    def test_hardening_env_defaults(self):
        env = launcher.hardening_env({})
        self.assertEqual(env, {
            "GOW3_FLATBUF_UBO": "0",
            "GOW3_CONST_UBO": "0",
            "GOW3_FS_CONTRACT": "0",
            "GOW3_RELAXED_FLOAT": "0",
            "GOW3_CRASH_REPORT": "1",
            "GOW3_CRASH_DUMP": "0",
            "GOW3_PIPELINE_BINARIES": "0",
            "GOW3_PARALLEL_WARMUP": "0",
            **FIXED_ON,
        })
        # The live per-game setting travels in probe-u*.ini via GOW3_CONFIG, not as a global env.
        self.assertNotIn("GOW3_TROPHY_NAMES_SHOW", env)
        self.assertNotIn("GOW3_TROPHY_NAMES", env)

    def test_each_toggle_flips_only_its_environment_variable(self):
        for key, default in TOGGLE_DEFAULTS.items():
            if key == "shader_const_ubo":
                continue  # dependent on the parent, covered separately
            variable = TOGGLE_ENV[key]
            with self.subTest(key=key):
                env = launcher.hardening_env({key: not default})
                self.assertEqual(env[variable], "0" if default else "1")
                self.assertEqual(env["GOW3_CONST_UBO"], "0")
                for fixed, value in FIXED_ON.items():
                    self.assertEqual(env[fixed], value, fixed)
                # Every other independent toggle keeps its default mapping.
                for other, other_default in TOGGLE_DEFAULTS.items():
                    if other == key:
                        continue
                    self.assertEqual(env[TOGGLE_ENV[other]], "1" if other_default else "0", other)

    def test_const_ubo_depends_on_flatbuf_ubo(self):
        env = launcher.hardening_env({"shader_const_ubo": True})
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("0", "0"))
        env = launcher.hardening_env({"shader_flatbuf_ubo": False, "shader_const_ubo": True})
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("0", "0"))
        env = launcher.hardening_env({"shader_flatbuf_ubo": True, "shader_const_ubo": True})
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("1", "1"))
        env = launcher.hardening_env({"shader_flatbuf_ubo": True, "shader_const_ubo": False})
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("1", "0"))

    def test_safe_fixes_are_always_on_and_old_switches_are_ignored(self):
        # Old configs cannot disable safe fixes that no longer have a launcher switch.
        config = {key: False for key in REMOVED_OPTIONS}
        env = launcher.hardening_env(config)
        for variable, value in FIXED_ON.items():
            self.assertEqual(env[variable], value, variable)

    def test_string_and_number_toggle_values(self):
        self.assertTrue(launcher.toggle_enabled({"x": "1"}, "x"))
        self.assertTrue(launcher.toggle_enabled({"x": "true"}, "x"))
        self.assertFalse(launcher.toggle_enabled({"x": "0"}, "x"))
        self.assertFalse(launcher.toggle_enabled({"x": "off"}, "x"))
        self.assertTrue(launcher.toggle_enabled({}, "x", True))
        self.assertFalse(launcher.toggle_enabled({}, "x", False))
        # Optional values still follow stored strings; old fixed-fix keys are ignored.
        self.assertEqual(launcher.hardening_env({"shader_early_fragment_tests": "0"})["GOW3_EARLY_FRAGMENT_TESTS"], "1")
        self.assertEqual(launcher.hardening_env({"pipeline_binaries": "true"})["GOW3_PIPELINE_BINARIES"], "1")

    def test_play_passes_hardening_env_and_keeps_trophy_names_per_game(self):
        source = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn("env.update(hardening_env(self.config))", source)
        self.assertIn('env.pop("GOW3_TROPHY_NAMES_SHOW", None)', source)
        self.assertNotIn('env.pop("GOW3_PARALLEL_WARMUP", None)', source)


class ParallelWarmupTests(unittest.TestCase):
    def test_mode_normalization_keeps_old_booleans(self):
        cases = [
            (True, "auto"), (False, "off"), (None, "off"), ("off", "off"), ("auto", "auto"),
            ("1", "auto"), ("true", "auto"), ("yes", "auto"), ("on", "auto"),
            (1, "auto"), (0, "off"), (2, "2"), (3, "3"), (4, "4"), (5, "5"), (6, "6"),
            ("2", "2"), ("6", "6"), ("7", "off"), (7, "off"), ("bogus", "off"), ("", "off"),
        ]
        for value, expected in cases:
            with self.subTest(value=value):
                self.assertEqual(launcher.parallel_warmup_mode(value), expected)

    def test_environment_passes_auto_or_explicit_threads(self):
        self.assertEqual(launcher.hardening_env({})["GOW3_PARALLEL_WARMUP"], "0")
        self.assertEqual(launcher.hardening_env({"parallel_warmup": False})["GOW3_PARALLEL_WARMUP"], "0")
        self.assertEqual(launcher.hardening_env({"parallel_warmup": True})["GOW3_PARALLEL_WARMUP"], "auto")
        self.assertEqual(launcher.hardening_env({"parallel_warmup": "auto"})["GOW3_PARALLEL_WARMUP"], "auto")
        self.assertEqual(launcher.hardening_env({"parallel_warmup": "off"})["GOW3_PARALLEL_WARMUP"], "0")
        for count in ("2", "3", "4", "5", "6"):
            self.assertEqual(launcher.hardening_env({"parallel_warmup": count})["GOW3_PARALLEL_WARMUP"], count)


class WaterRippleMappingTests(unittest.TestCase):
    def test_probe_applies_the_patch_with_the_launcher_default(self):
        env = launcher.hardening_env({})
        with mock.patch.dict(os.environ, {"UNCHARTED_WATER_RIPPLE_DT": env["UNCHARTED_WATER_RIPPLE_DT"]}, clear=True):
            for executable in EXECUTABLES:
                self.assertEqual(probe.water_ripple_dt_patches(executable),
                                 probe.WATER_RIPPLE_DT_PATCHES[executable])

    def test_old_water_ripple_off_setting_is_ignored_by_the_launcher(self):
        env = launcher.hardening_env({"water_ripple_dt": False})
        self.assertEqual(env["UNCHARTED_WATER_RIPPLE_DT"], "1")
        with mock.patch.dict(os.environ, {"UNCHARTED_WATER_RIPPLE_DT": env["UNCHARTED_WATER_RIPPLE_DT"]}, clear=True):
            for executable in EXECUTABLES:
                self.assertEqual(probe.water_ripple_dt_patches(executable),
                                 probe.WATER_RIPPLE_DT_PATCHES[executable])

    def test_explicit_on_is_not_overwritten(self):
        with mock.patch.dict(os.environ, {"UNCHARTED_WATER_RIPPLE_DT": "1"}, clear=True):
            for executable in EXECUTABLES:
                self.assertEqual(probe.water_ripple_dt_patches(executable),
                                 probe.WATER_RIPPLE_DT_PATCHES[executable])


class CrashToggleMappingTests(unittest.TestCase):
    def test_reports_and_minidumps_map_to_their_runtime_variables(self):
        default = launcher.hardening_env({})
        self.assertEqual((default["GOW3_CRASH_REPORT"], default["GOW3_CRASH_DUMP"]), ("1", "0"))
        reports_off = launcher.hardening_env({"crash_reports": False})
        self.assertEqual((reports_off["GOW3_CRASH_REPORT"], reports_off["GOW3_CRASH_DUMP"]), ("0", "0"))
        dumps_off = launcher.hardening_env({"crash_minidumps": False})
        self.assertEqual((dumps_off["GOW3_CRASH_REPORT"], dumps_off["GOW3_CRASH_DUMP"]), ("1", "0"))
        dumps_on = launcher.hardening_env({"crash_minidumps": True})
        self.assertEqual((dumps_on["GOW3_CRASH_REPORT"], dumps_on["GOW3_CRASH_DUMP"]), ("1", "1"))
        both_off = launcher.hardening_env({"crash_reports": False, "crash_minidumps": False})
        self.assertEqual((both_off["GOW3_CRASH_REPORT"], both_off["GOW3_CRASH_DUMP"]), ("0", "0"))
        # The crash directory is still probe's choice; the toggles only write the two switches.
        for env in (default, reports_off, dumps_off, dumps_on, both_off):
            self.assertNotIn("GOW3_CRASH_DIR", env)


class PipelineBinaryTests(unittest.TestCase):
    def test_launcher_maps_the_experimental_toggle(self):
        self.assertEqual(launcher.hardening_env({})["GOW3_PIPELINE_BINARIES"], "0")
        self.assertEqual(launcher.hardening_env({"pipeline_binaries": True})["GOW3_PIPELINE_BINARIES"], "1")

    def test_probe_reads_the_flag_like_the_runtime(self):
        for value in ("1", "true", "yes"):
            self.assertTrue(probe.pipeline_binaries_requested({"GOW3_PIPELINE_BINARIES": value}), value)
        # EmulatorSettingsImpl::Flag looks at the first character only (1/y/t); the launcher
        # always writes "1" or "0", so that is what the runtime and the probe cleanup agree on.
        for value in ("0", "false", "off", "on", "", None):
            env = {} if value is None else {"GOW3_PIPELINE_BINARIES": value}
            self.assertFalse(probe.pipeline_binaries_requested(env), value)

    def _make_store(self, root):
        cache = Path(root) / "cache"
        store = cache / "big2-ps4_Shipping" / "pipeline-binaries"
        store.mkdir(parents=True)
        (store / "pipeline.bin").write_bytes(b"binary")
        return cache, store

    def test_enabled_launch_keeps_the_store(self):
        with tempfile.TemporaryDirectory() as tmp:
            cache, store = self._make_store(tmp)
            env = launcher.hardening_env({"pipeline_binaries": True})
            self.assertTrue(probe.configure_pipeline_binaries(env, cache))
            self.assertEqual(env["GOW3_PIPELINE_BINARIES"], "1")
            time.sleep(0.05)
            self.assertTrue(store.exists())
            self.assertTrue((store / "pipeline.bin").exists())

    def test_disabled_launch_cleans_the_store(self):
        for overrides in ({}, {"pipeline_binaries": False}):
            with self.subTest(overrides=overrides), tempfile.TemporaryDirectory() as tmp:
                cache, store = self._make_store(tmp)
                env = launcher.hardening_env(overrides)
                self.assertEqual(env["GOW3_PIPELINE_BINARIES"], "0")
                self.assertFalse(probe.configure_pipeline_binaries(env, cache))
                deadline = time.monotonic() + 3.0
                while store.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertFalse(store.exists())
                self.assertFalse(cache.joinpath("big2-ps4_Shipping", "pipeline-binaries").exists())

    def test_probe_defaults_to_off_when_unset(self):
        with tempfile.TemporaryDirectory() as tmp:
            cache, store = self._make_store(tmp)
            env = {}
            self.assertFalse(probe.configure_pipeline_binaries(env, cache))
            self.assertEqual(env["GOW3_PIPELINE_BINARIES"], "0")
            deadline = time.monotonic() + 3.0
            while store.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertFalse(store.exists())


class SettingsPersistenceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.tmp = Path(self.temp.name)
        self.user = self.tmp / "user"
        self.user.mkdir()
        self.old = {name: getattr(launcher, name) for name in
                    ("ROOT", "USER_DIR", "INI_FILE", "CONFIG_FILE", "PREFIX_CONFIG_FILE", "PORTABLE_CONFIG_FILE")}
        self.addCleanup(self._restore)
        launcher.ROOT = self.tmp / "port"
        launcher.USER_DIR = self.user
        launcher.INI_FILE = self.user / "probe.ini"
        launcher.CONFIG_FILE = self.tmp / "launcher.json"
        launcher.PREFIX_CONFIG_FILE = launcher.CONFIG_FILE
        launcher.PORTABLE_CONFIG_FILE = self.tmp / "portable.json"

    def _restore(self):
        for name, value in self.old.items():
            setattr(launcher, name, value)

    def base_config(self, **extra):
        config = {"version": 10, "game": "u1", "check_updates": False,
                  "games": {key: {"preset": "medium", "resolution": "1920x1080", "aspect": "16:9",
                                  "multithreaded": False, "save_profile": "1", "upscale": "off"}
                            for key in launcher.GAME_KEYS}}
        config.update(extra)
        return config

    def test_read_config_fills_new_defaults_and_normalizes_warmup(self):
        launcher.CONFIG_FILE.write_text(json.dumps(self.base_config()), encoding="utf-8")
        config = launcher.read_config()
        for key, default in TOGGLE_DEFAULTS.items():
            self.assertIs(config[key], default, key)
        self.assertEqual(config["parallel_warmup"], "off")
        for legacy, expected in ((True, "auto"), (False, "off"), ("1", "auto"), ("4", "4"), ("bogus", "off")):
            with self.subTest(legacy=legacy):
                launcher.CONFIG_FILE.write_text(json.dumps(self.base_config(parallel_warmup=legacy)), encoding="utf-8")
                self.assertEqual(launcher.read_config()["parallel_warmup"], expected)

    def test_toggle_values_round_trip_through_launcher_json(self):
        launcher.CONFIG_FILE.write_text(json.dumps(self.base_config()), encoding="utf-8")
        config = launcher.read_config()
        for key, default in TOGGLE_DEFAULTS.items():
            config[key] = not default
        config["shader_flatbuf_ubo"] = True
        config["parallel_warmup"] = "5"
        launcher.write_config(config)
        again = launcher.read_config()
        for key, default in TOGGLE_DEFAULTS.items():
            self.assertIs(again[key], not default, key)
        self.assertEqual(again["parallel_warmup"], "5")
        # The env follows what was persisted; safe fixes stay on and constant-only buffers off.
        env = launcher.hardening_env(again)
        self.assertEqual(env["GOW3_FLATBUF_UBO"], "1")
        self.assertEqual(env["GOW3_CONST_UBO"], "1")
        self.assertEqual(env["GOW3_FS_CONTRACT"], "1")
        self.assertEqual(env["GOW3_RELAXED_FLOAT"], "1")
        self.assertEqual(env["GOW3_CRASH_REPORT"], "0")
        self.assertEqual(env["GOW3_CRASH_DUMP"], "1")
        self.assertEqual(env["GOW3_PIPELINE_BINARIES"], "1")
        self.assertEqual(env["GOW3_PARALLEL_WARMUP"], "5")
        for variable, value in FIXED_ON.items():
            self.assertEqual(env[variable], value, variable)

    def test_trophy_names_is_per_game_runtime_ini_setting(self):
        # Missing key: on (the runtime's default and the launcher's INI_DEFAULTS).
        self.assertEqual(launcher.read_ini("u1")["trophy_names"], "1")
        self.assertEqual(launcher.read_ini("u2")["trophy_names"], "1")
        launcher.write_ini("u2", {"trophy_names": "0"})
        self.assertEqual(launcher.read_ini("u2")["trophy_names"], "0")
        self.assertEqual(launcher.read_ini("u1")["trophy_names"], "1")  # per game
        launcher.write_ini("u2", {"trophy_names": "1"})
        self.assertEqual(launcher.read_ini("u2")["trophy_names"], "1")
        # The launcher does not turn the per-game setting into one global environment override.
        self.assertNotIn("GOW3_TROPHY_NAMES_SHOW", launcher.hardening_env({}))
        # GOW3_TROPHY_NAMES stays the cache-path variable passed by probe.add_trophy_names.


class RuntimeTrophyWiringTests(unittest.TestCase):
    """The C++ side of the live switch (the settings test covers parsing/persistence)."""

    def setUp(self):
        shim = ROOT / "gow3_pc" / "gpu" / "shim"
        self.header = (shim / "gow3_settings.h").read_text(encoding="utf-8")
        self.settings = (shim / "gow3_settings.cpp").read_text(encoding="utf-8")
        self.trophies = (shim / "gow3_trophies.cpp").read_text(encoding="utf-8")
        self.overlay = (shim / "gow3_overlay.cpp").read_text(encoding="utf-8")

    def test_runtime_setting_key_and_override_are_distinct_from_cache_path(self):
        self.assertIn("std::atomic<bool> trophy_names{true};", self.header)
        self.assertIn('key == "trophy_names"', self.settings)
        self.assertIn("trophy_names=%d", self.settings)
        self.assertIn('{"GOW3_TROPHY_NAMES_SHOW", "trophy_names"}', self.settings)
        # The cache path variable still points at the names cache, not at the visibility switch.
        self.assertIn('std::getenv("GOW3_TROPHY_NAMES")', self.trophies)

    def test_trophies_read_the_live_setting_for_list_and_popups(self):
        self.assertIn('#include "gow3_settings.h"', self.trophies)
        self.assertGreaterEqual(self.trophies.count("Gow3Settings::Get().trophy_names.load()"), 2)
        # The names cache is still loaded unconditionally in SetList so the live toggle works.
        self.assertIn("LoadNames(names_path)", self.trophies)

    def test_overlay_exposes_the_live_checkbox_in_the_trophies_tab(self):
        self.assertIn('Checkbox("Show trophy names and descriptions", s.trophy_names);', self.overlay)
        start = self.overlay.index("void TrophiesTab()")
        end = self.overlay.index("void Menu()", start)
        self.assertIn("Checkbox(\"Show trophy names and descriptions\", s.trophy_names);",
                      self.overlay[start:end])


class LauncherUiWiringTests(unittest.TestCase):
    """Builds the real launcher headless in a temporary port folder and flips the new rows."""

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
        (self.port / "gow3_pc" / "out").mkdir(parents=True)
        self.user = self.port / "analysis" / "uncharted-user"
        self.user.mkdir(parents=True)
        self.old_globals = {name: getattr(launcher, name)
                            for name in ("ROOT", "USER_DIR", "INI_FILE", "CONFIG_FILE",
                                         "PREFIX_CONFIG_FILE", "PORTABLE_CONFIG_FILE")}
        launcher.ROOT = self.port
        launcher.USER_DIR = self.user
        launcher.INI_FILE = self.user / "probe.ini"
        launcher.CONFIG_FILE = self.tmp / "launcher.json"
        launcher.PREFIX_CONFIG_FILE = launcher.CONFIG_FILE
        launcher.PORTABLE_CONFIG_FILE = self.tmp / "portable.json"
        launcher.CONFIG_FILE.write_text(json.dumps({
            "check_updates": False, "game": "u2", "version": 10,
            "games": {key: {"preset": "medium", "resolution": "1920x1080", "aspect": "16:9",
                            "multithreaded": False, "save_profile": "1", "upscale": "off"}
                      for key in launcher.GAME_KEYS},
        }), encoding="utf-8")
        self.reader = mock.patch.object(launcher.dlls, "read_file_version", return_value=None)
        self.reader.start()
        self.addCleanup(self.reader.stop)
        self.app = None

    def tearDown(self):
        if self.app is not None:
            self.app.root.destroy()
        for name, value in self.old_globals.items():
            setattr(launcher, name, value)

    def make_app(self):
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

    def test_every_new_row_exists_and_toggles_its_env_value(self):
        app = self.make_app()
        for key in TOGGLE_DEFAULTS:
            self.assertIn(key, app.widgets, key)
            self.assertIsInstance(app.widgets[key], launcher.Toggle, key)
        self.assertIsInstance(app.widgets["parallel_warmup"], launcher.Segmented)
        self.assertIsInstance(app.widgets["trophy_names"], launcher.Toggle)

        for key in REMOVED_OPTIONS:
            self.assertNotIn(key, app.widgets, key)
            self.assertNotIn(key, launcher.HARDENING_TOGGLES, key)
        self.assertFalse(app.widgets["shader_flatbuf_ubo"].value)
        const = app.widgets["shader_const_ubo"]
        self.assertFalse(const.value)
        self.assertFalse(const.enabled)
        self.assertEqual(str(const.title_label.cget("fg")), launcher.DIM)
        self.assertEqual(str(const.hint_label.cget("fg")), launcher.DIM)
        self.assertFalse(app.widgets["shader_fs_contract"].value)
        self.assertFalse(app.widgets["shader_relaxed_float"].value)
        self.assertTrue(app.widgets["crash_reports"].value)
        self.assertFalse(app.widgets["crash_minidumps"].value)
        self.assertFalse(app.widgets["pipeline_binaries"].value)
        self.assertEqual(app.widgets["parallel_warmup"].value, "off")
        self.assertTrue(app.widgets["trophy_names"].value)

        # Experimental shader toggles: on through the widgets, saved and mapped to env.
        app.widgets["shader_fs_contract"].set(True, notify=True)
        app.widgets["shader_relaxed_float"].set(True, notify=True)
        app.widgets["shader_flatbuf_ubo"].set(True, notify=True)
        env = launcher.hardening_env(app.config)
        self.assertEqual(env["GOW3_FS_CONTRACT"], "1")
        self.assertEqual(env["GOW3_RELAXED_FLOAT"], "1")
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("1", "0"))
        self.assertTrue(const.enabled)
        # The dependent row uses regular description text while available, never white, and
        # is dimmed while unavailable.
        self.assertEqual(str(const.title_label.cget("fg")), launcher.MUTED)
        self.assertEqual(str(const.hint_label.cget("fg")), launcher.MUTED)
        self.assertNotEqual(str(const.title_label.cget("fg")), launcher.TEXT)
        const.set(True, notify=True)
        env = launcher.hardening_env(app.config)
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("1", "1"))
        app.widgets["shader_flatbuf_ubo"].set(False, notify=True)
        self.assertFalse(const.enabled)
        self.assertEqual(str(const.title_label.cget("fg")), launcher.DIM)
        self.assertEqual(str(const.hint_label.cget("fg")), launcher.DIM)
        env = launcher.hardening_env(app.config)
        self.assertEqual((env["GOW3_FLATBUF_UBO"], env["GOW3_CONST_UBO"]), ("0", "0"))

        # Crash diagnostics and pipeline binaries.
        app.widgets["crash_reports"].set(False, notify=True)
        app.widgets["crash_minidumps"].set(True, notify=True)
        app.widgets["pipeline_binaries"].set(True, notify=True)
        env = launcher.hardening_env(app.config)
        self.assertEqual(env["GOW3_CRASH_REPORT"], "0")
        self.assertEqual(env["GOW3_CRASH_DUMP"], "1")
        self.assertEqual(env["GOW3_PIPELINE_BINARIES"], "1")

        # Parallel warm-up choice.
        app.widgets["parallel_warmup"].set("auto", notify=True)
        self.assertEqual(launcher.hardening_env(app.config)["GOW3_PARALLEL_WARMUP"], "auto")
        app.widgets["parallel_warmup"].set("4", notify=True)
        self.assertEqual(launcher.hardening_env(app.config)["GOW3_PARALLEL_WARMUP"], "4")
        app.widgets["parallel_warmup"].set("off", notify=True)
        self.assertEqual(launcher.hardening_env(app.config)["GOW3_PARALLEL_WARMUP"], "0")

        # Trophy names: live runtime ini setting of the selected game (u2), persisted there.
        app.widgets["trophy_names"].set(False, notify=True)
        self.assertEqual(launcher.read_ini("u2")["trophy_names"], "0")
        self.assertEqual(launcher.read_ini("u1")["trophy_names"], "1")
        app.widgets["trophy_names"].set(True, notify=True)
        self.assertEqual(launcher.read_ini("u2")["trophy_names"], "1")

        # Everything persisted in launcher.json with the expected types.
        saved = json.loads(launcher.CONFIG_FILE.read_text(encoding="utf-8"))
        self.assertIs(saved["shader_fs_contract"], True)
        self.assertIs(saved["shader_relaxed_float"], True)
        self.assertIs(saved["shader_flatbuf_ubo"], False)
        self.assertIs(saved["shader_const_ubo"], True)
        self.assertIs(saved["crash_reports"], False)
        self.assertIs(saved["crash_minidumps"], True)
        self.assertIs(saved["pipeline_binaries"], True)
        self.assertEqual(saved["parallel_warmup"], "off")

    def test_trophy_row_follows_changes_saved_in_game(self):
        app = self.make_app()
        launcher.write_ini("u2", {"trophy_names": "0"})
        app.reload_ini()
        app.refresh_controls()
        self.assertFalse(app.widgets["trophy_names"].value)
        launcher.write_ini("u2", {"trophy_names": "1"})
        app.reload_ini()
        app.refresh_controls()
        self.assertTrue(app.widgets["trophy_names"].value)

    def test_performance_counter_row_is_below_the_trophy_names_row(self):
        app = self.make_app()
        trophy_row = app.widgets["trophy_names"].master
        counter_row = app.widgets["show_fps"].master
        page = trophy_row.master
        order = page.pack_slaves()
        self.assertLess(order.index(trophy_row), order.index(counter_row))
        self.assertTrue(app.widgets["show_fps"].title_label.cget("text") == "Show performance counter")


class ParallelWarmupConfigCompatibilityTests(unittest.TestCase):
    def test_read_config_reads_old_bool_configs(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            old = {name: getattr(launcher, name) for name in
                   ("CONFIG_FILE", "PREFIX_CONFIG_FILE", "PORTABLE_CONFIG_FILE", "USER_DIR", "INI_FILE")}
            try:
                launcher.CONFIG_FILE = tmp / "launcher.json"
                launcher.PREFIX_CONFIG_FILE = launcher.CONFIG_FILE
                launcher.PORTABLE_CONFIG_FILE = tmp / "portable.json"
                launcher.USER_DIR = tmp / "user"
                launcher.INI_FILE = launcher.USER_DIR / "probe.ini"
                for value, expected in ((True, "auto"), (False, "off")):
                    with self.subTest(value=value):
                        launcher.CONFIG_FILE.write_text(json.dumps({"version": 10, "game": "u1",
                                                                     "parallel_warmup": value}),
                                                         encoding="utf-8")
                        self.assertEqual(launcher.read_config()["parallel_warmup"], expected)
            finally:
                for name, value in old.items():
                    setattr(launcher, name, value)


if __name__ == "__main__":
    unittest.main()
