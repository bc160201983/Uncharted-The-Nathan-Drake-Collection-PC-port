"""Launcher key capture names (adapted from Supermedo/uncharted_pc #473/#809)."""
import importlib.util
from pathlib import Path
import sys
import unittest
from unittest import mock

from paths import ROOT

LAUNCHER_DIR = ROOT.parent / 'launcher'
if str(LAUNCHER_DIR) not in sys.path:
    sys.path.insert(0, str(LAUNCHER_DIR))
SPEC = importlib.util.spec_from_file_location('gow3_launcher_atomic',
                                              LAUNCHER_DIR / 'uncharted_launcher.pyw')
LAUNCHER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(LAUNCHER)


class KeyNameTests(unittest.TestCase):
    def test_windows_numpad_uses_keycode_not_the_main_row_keysym(self):
        with mock.patch.object(LAUNCHER.sys, 'platform', 'win32'):
            for keycode, keysym, expected in ((0x68, '8', 'Keypad 8'), (0x60, 'Insert', 'Keypad 0'),
                                              (0x6B, 'plus', 'Keypad +'), (0x6E, 'period', 'Keypad .'),
                                              (0x6F, 'slash', 'Keypad /')):
                with self.subTest(keysym=keysym):
                    self.assertEqual(LAUNCHER.sdl_key_name(keysym, keycode), expected)
            # The main-row keys keep their own names (their keycodes are not in the numpad range).
            self.assertEqual(LAUNCHER.sdl_key_name('8', 0x38), '8')
            self.assertEqual(LAUNCHER.sdl_key_name('bracketleft', 0xDB), '[')

    def test_numpad_keysyms_work_on_other_platforms(self):
        with mock.patch.object(LAUNCHER.sys, 'platform', 'linux'):
            self.assertEqual(LAUNCHER.sdl_key_name('KP_8', 0x68), 'Keypad 8')
            self.assertEqual(LAUNCHER.sdl_key_name('KP_Add', 0x6B), 'Keypad +')

    def test_windows_menu_and_bracket_keysym_aliases(self):
        with mock.patch.object(LAUNCHER.sys, 'platform', 'win32'):
            self.assertEqual(LAUNCHER.sdl_key_name('Menu', 93), 'Application')
            self.assertEqual(LAUNCHER.sdl_key_name('[', 219), '[')
            self.assertEqual(LAUNCHER.sdl_key_name(']', 221), ']')
            self.assertEqual(LAUNCHER.sdl_key_name('bracketleft', 219), '[')
            self.assertEqual(LAUNCHER.sdl_key_name('bracketright', 221), ']')


if __name__ == '__main__':
    unittest.main()
