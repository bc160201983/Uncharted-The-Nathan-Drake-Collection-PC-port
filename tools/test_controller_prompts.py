"""Static checks for controller button-prompt labels (#133, #135)."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
PAD = (ROOT / "gow3_pc" / "src" / "runtime_pad.c").read_text(encoding="utf-8")
PROMPTS = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_prompts.cpp").read_text(encoding="utf-8")
LAUNCHER = (ROOT / "launcher" / "uncharted_launcher.pyw").read_text(encoding="utf-8")
OVERLAY = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_overlay.cpp").read_text(encoding="utf-8")


class ControllerPromptTests(unittest.TestCase):
    def test_nintendo_switch_pads_get_their_own_names(self):
        self.assertIn("SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO", PAD)
        self.assertIn("SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR", PAD)
        for token in ('"#NL"', '"#NR"', '"#ZL"', '"#ZR"', '"#PLUS"', '"#MINUS"'):
            self.assertIn(token, PAD)
            name = token[2:-1]
            self.assertIn(f'"{name}"', PROMPTS)

    def test_face_buttons_keep_sdl_labels_for_nintendo(self):
        start = PAD.index("static const char *pad_prompt")
        end = PAD.index("/* When the controller", start)
        body = PAD[start:end]
        self.assertIn("SDL_GetGamepadButtonLabel(g,(SDL_GamepadButton)button)", body)
        self.assertIn("SDL_GAMEPAD_BUTTON_LABEL_A: return \"#A\"", body)
        self.assertIn("nintendo=g && !xbox_letters && pad_is_nintendo(g)", body)

    def test_xbox_dpad_uses_drawn_direction_buttons(self):
        for direction in ("UP", "DOWN", "LEFT", "RIGHT"):
            self.assertIn(f'"#DPAD_{direction}"', PAD)
            self.assertIn(f'name == "DPAD_{direction}"', PROMPTS)
        # The cluster draws controller labels through DrawBinding (which handles '#') rather
        # than passing them to DrawKey, which would print literal "#DPAD_UP" text.
        start = PROMPTS.index("void DrawCluster(")
        end = PROMPTS.index("void DrawPlan(", start)
        cluster = PROMPTS[start:end]
        self.assertIn("label[0] == '#'", cluster)
        self.assertIn("DrawBinding(", cluster)

    def test_non_playstation_touchpad_uses_the_pad_back_button(self):
        self.assertIn("labels[GOW3_PROMPT_TOUCHPAD]=pad_prompt(g,xbox_letters,SDL_GAMEPAD_BUTTON_BACK)",
                      PAD)
        self.assertNotIn('labels[GOW3_PROMPT_TOUCHPAD]="#VIEW"', PAD)

    def test_accessibility_hold_to_repeat_is_wired_through_launcher_and_runtime(self):
        self.assertIn('"qte_hold": False', LAUNCHER)
        self.assertIn('env["GOW3_QTE_HOLD"] = "1" if self.config.get("qte_hold", False) else "0"', LAUNCHER)
        self.assertIn("Accessibility: hold instead of mashing face buttons", LAUNCHER)
        self.assertIn('getenv("GOW3_QTE_HOLD")', PAD)
        self.assertIn("qte_hold_face_buttons(d);", PAD)
        self.assertIn("qte_hold_buttons(d->buttons,face,d->timestamp,since,&last,enabled)", PAD)

    def test_vertical_mouse_speed_matches_runtime_range(self):
        self.assertIn('("10.0", "10x")', LAUNCHER)
        self.assertIn('PercentRow("Mouse up/down speed", s.mouse_vertical, 25, 1000,', OVERLAY)


if __name__ == "__main__":
    unittest.main()
