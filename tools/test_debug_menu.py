"""Static checks for the opt-in Naughty Dog debug-menu patch (#399)."""
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import probe_uncharted as probe  # noqa: E402


class DebugMenuTests(unittest.TestCase):
    def test_all_three_games_set_the_debug_flag_and_jump(self):
        self.assertEqual(set(probe.DEBUG_MENU_PATCHES), set(probe.PATCHES))
        for executable, groups in probe.DEBUG_MENU_PATCHES.items():
            self.assertEqual(len(groups), 1)
            description, variants = groups[0]
            self.assertIn("debug menu enabled", description)
            self.assertEqual(len(variants), 1)
            pattern, edits = variants[0]
            self.assertRegex(pattern, r"^80 b[bf] ba 39 00 00 00 74 36 c6 ")
            self.assertEqual(edits, [
                (6, bytes.fromhex("00"), bytes.fromhex("01")),
                (7, bytes.fromhex("74"), bytes.fromhex("eb")),
            ])

    def test_patch_sets_the_debug_flag_and_runs_the_init_block(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / "image.bin"
            original = bytes.fromhex(
                "00 80 bf ba 39 00 00 00 74 36 c6 87 16 4c 00 00 01 c6 87 02 00")
            image.write_bytes(original)
            probe.apply_patches(image, probe.DEBUG_MENU_PATCHES["big3-ps4_Shipping.elf"])
            patched = image.read_bytes()
            self.assertEqual(patched, bytes.fromhex(
                "00 80 bf ba 39 00 00 01 eb 36 c6 87 16 4c 00 00 01 c6 87 02 00"))

    def test_debug_menu_is_opt_in_and_wired_through_launcher(self):
        source = (ROOT / "tools" / "probe_uncharted.py").read_text(encoding="utf-8")
        self.assertIn('if os.environ.get("UNCHARTED_DEBUG_MENU", "0") == "1":', source)
        self.assertIn("patches.extend(DEBUG_MENU_PATCHES.get(executable, []))", source)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn('"debug_menu": False', launcher)
        self.assertIn('env["UNCHARTED_DEBUG_MENU"] = "1" if self.config.get("debug_menu", False) else "0"', launcher)
        self.assertIn("Naughty Dog debug menu (experimental)", launcher)
        self.assertIn("L3 + Touchpad Left", launcher)
        self.assertIn("L3 + Touchpad Right", launcher)

    def test_non_playstation_shortcuts_reach_the_upper_touch_quadrants(self):
        pad = (ROOT / "gow3_pc" / "src" / "runtime_pad.c").read_text(encoding="utf-8")
        self.assertIn('const char *e=getenv("UNCHARTED_DEBUG_MENU"); enabled=e && e[0]==\'1\';', pad)
        self.assertIn("const uint16_t y=(debug_menu_enabled() && (d->buttons & BTN_L3)) ? 235 : 471;", pad)
        self.assertIn("bool f7=k[SDL_SCANCODE_F7], f8=k[SDL_SCANCODE_F8];", pad)
        self.assertIn("f7=(GetAsyncKeyState(VK_F7)&0x8000)!=0;", pad)
        self.assertIn("f8=(GetAsyncKeyState(VK_F8)&0x8000)!=0;", pad)
        self.assertIn("d->buttons|=BTN_L3|CLICK_LEFT; keyboard_used=1;", pad)
        self.assertIn("d->buttons|=BTN_L3|CLICK_RIGHT; keyboard_used=1;", pad)
        self.assertIn("if (debug_menu_enabled() && SDL_GetNumGamepadTouchpads(g)<=0) {", pad)
        self.assertIn("const bool back=SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_BACK)", pad)
        self.assertIn("const bool start=SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_START)", pad)
        self.assertIn("d->buttons|=BTN_L3|CLICK_LEFT;", pad)
        self.assertIn("d->buttons|=BTN_L3|CLICK_RIGHT;", pad)
        launcher = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
        self.assertIn("keyboard F7 = Quick Menu, F8 = Dev Menu", launcher)
        self.assertIn("L3 and press Back/View/Minus for the Quick Menu", launcher)
        self.assertIn("Start/Menu/Plus", launcher)


if __name__ == "__main__":
    unittest.main()
