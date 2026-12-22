"""Static regression checks for the mouse hooks added for #250 and #366."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
MOUSELOOK = (ROOT / "gow3_pc" / "src" / "runtime_mouselook.c").read_text(encoding="utf-8")


class MouseHookTests(unittest.TestCase):
    def test_u1_and_u2_non_zoom_aiming_cameras_have_direct_mouse_hooks(self):
        for name, address in (("Uncharted 1 (aiming/gun camera)", "0xa1750"),
                              ("Uncharted 2 (aiming/gun camera)", "0x40fd10")):
            self.assertIn(f'"{name}"', MOUSELOOK)
            self.assertIn(address, MOUSELOOK)
        self.assertIn("u1_aiming_camera_input", MOUSELOOK)
        self.assertIn("u2_aiming_camera_input", MOUSELOOK)
        self.assertIn("GOW3_MOUSE_LOOK_U1_AIMING", MOUSELOOK)
        self.assertIn("GOW3_MOUSE_LOOK_U2_AIMING", MOUSELOOK)
        self.assertIn("shadow_params + 0x10", MOUSELOOK)
        self.assertIn("shadow_input + 8", MOUSELOOK)
        self.assertIn("shadow_input + 0xc", MOUSELOOK)
        self.assertIn("shadow + 0x5c", MOUSELOOK)
        self.assertIn("shadow + 0x60", MOUSELOOK)
        # Both handlers leave RMB to the verified CameraControlZoom hook.
        self.assertEqual(MOUSELOOK.count("|| runtime_pad_aim_held()) return NULL;"), 2)

    def test_u1_aiming_uses_full_angle_and_degrees_for_pitch(self):
        start = MOUSELOOK.index("static ABI void *u1_aiming_camera_input")
        end = MOUSELOOK.index("/* gow3 24 Oct 2026: direct mouse aim", start)
        body = MOUSELOOK[start:end]
        self.assertIn("0.017453292f", body)
        self.assertIn("57.29578f", body)
        self.assertIn("const float speed = *(const float *)(image + 0xa4cb10);", body)

    def test_new_continuing_u1_aim_controller_keeps_current_delta(self):
        self.assertIn("u1_press.given[slot].dx = continues ? u1_press.dx - dx : 0.0f;", MOUSELOOK)
        self.assertIn("u1_press.given[slot].dy = continues ? u1_press.dy - dy : 0.0f;", MOUSELOOK)
        self.assertNotIn("u1_press.given[slot].dx = continues ? u1_press.dx : 0.0f;", MOUSELOOK)


if __name__ == "__main__":
    unittest.main()
