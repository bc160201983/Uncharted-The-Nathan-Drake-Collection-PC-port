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

    def test_u2_u3_mounted_guns_turn_directly_without_aim_button(self):
        self.assertIn("static volatile uint64_t look_camera_ms;", MOUSELOOK)
        take_look = MOUSELOOK[MOUSELOOK.index("static int take_look("):
                              MOUSELOOK.index("/* gow3 24 Oct 2026: the games' own invert")]
        self.assertIn("look_camera_ms = now_ms();", take_look)
        active = MOUSELOOK[MOUSELOOK.index("static int aim_active("):
                           MOUSELOOK.index("/* The mouse for an aim camera")]
        self.assertIn("runtime_pad_aim_held()", active)
        self.assertIn("(int64_t)(now_ms() - look_camera_ms) > 250", active)
        aim_input = MOUSELOOK[MOUSELOOK.index("static void aim_input("):
                              MOUSELOOK.index("static ABI void *u2_aim_camera_input")]
        self.assertIn("if (!enabled || !aim_active())", aim_input)
        aim_take = MOUSELOOK[MOUSELOOK.index("static int aim_take("):
                             MOUSELOOK.index("/* Turns an aim camera's direction")]
        self.assertIn("if (!aim_active() || !take_mouse(dx, dy)", aim_take)

    def test_u3_fast_mouse_camera_sway_takes_update_snap_path(self):
        # The follow-camera position spring lags far behind a fast mouse turn and then visibly
        # sways back. The input hook raises its own one-frame pulse; a patch at the update's
        # spring gate consumes it to take the game's immediate-position path. The game's camera
        # flag (+0x76a0) stays untouched because another camera predicate reads it.
        self.assertIn("static volatile unsigned char u3_mouse_snap;", MOUSELOOK)
        body = MOUSELOOK[MOUSELOOK.index("static ABI void *u3_camera_input"):
                         MOUSELOOK.index("/* Yaw about +Y, shared by Uncharted 2 and 3")]
        self.assertIn("u3_mouse_snap = took && (dx != 0.0f || dy != 0.0f);", body)
        self.assertNotIn("camera[0x76a0] =", MOUSELOOK)
        install = MOUSELOOK[MOUSELOOK.index("static void install_u3_mouse_snap"):
                            MOUSELOOK.index("/* Uncharted 1: the two stick reads", MOUSELOOK.index("static void install_u3_mouse_snap"))]
        self.assertIn("0x4e975e", install)
        self.assertIn("0x4e9768", install)
        self.assertIn("0x4e977b", install)
        self.assertIn("patch_jump(0x4e975e, sizeof(expected), stub)", install)
        patches = MOUSELOOK[MOUSELOOK.index("void runtime_mouselook_install_patches"):
                            MOUSELOOK.index("/* The cover camera", MOUSELOOK.index("void runtime_mouselook_install_patches"))]
        self.assertIn("install_u3_mouse_snap();", patches)
        self.assertIn("if (!image) return;", patches)

    def test_u2_fast_mouse_camera_sway_uses_immediate_spring_rate(self):
        # U2's follow update 0x42d940 runs the same positional spring (target +0x9d50, velocity
        # +0x9d60, position +0x9d70, rate +0x9ef4) but has no snap-flag path. On mouse-turn
        # pulses its rate load at 0x42e085 is replaced by 550 for that update only.
        self.assertIn("static volatile unsigned char u2_mouse_snap;", MOUSELOOK)
        body = MOUSELOOK[MOUSELOOK.index("static ABI void *u2_camera_input"):
                         MOUSELOOK.index("/* Uncharted 1 (1.02): the cameras' input step")]
        self.assertIn("u2_mouse_snap = took && (dx != 0.0f || dy != 0.0f);", body)
        install = MOUSELOOK[MOUSELOOK.index("static void install_u2_mouse_snap"):
                            MOUSELOOK.index("/* Uncharted 1: the two stick reads", MOUSELOOK.index("static void install_u2_mouse_snap"))]
        self.assertIn("0x42e085", install)
        self.assertIn("0x42e08e", install)
        self.assertIn("0x44098000u", install)
        self.assertIn("patch_jump(0x42e085, sizeof(expected), stub)", install)
        patches = MOUSELOOK[MOUSELOOK.index("void runtime_mouselook_install_patches"):
                            MOUSELOOK.index("/* The cover camera", MOUSELOOK.index("void runtime_mouselook_install_patches"))]
        self.assertIn("install_u2_mouse_snap();", patches)

    def test_u1_aim_transition_uses_native_stick_until_aim_camera_settles(self):
        # U1's aim zoom-in rebuilds the newest CameraControlZoom direction every frame; direct
        # aim turns are discarded during that animation. The camera hook explicitly marks the
        # transition (any older stack member, including the follow camera) and the pad keeps the
        # mouse on the game's native right-stick aim path (what the controller uses) until the
        # persistent aim camera is ready, then direct aim resumes.
        for name, address in (("Uncharted 1 (zoom camera update)", "0xc43b0"),
                              ("Uncharted 1 (aim)", "0x276a10")):
            self.assertIn(f'"{name}"', MOUSELOOK)
            self.assertIn(address, MOUSELOOK)
        self.assertIn("(void *)u1_zoom_update},", MOUSELOOK)
        self.assertEqual(MOUSELOOK.count("(void *)u1_aim_input},"), 1)
        for rejected in ("0x275580", "u1_aim_watch", "u1_final_pose", "u1_render_cam_debug",
                         "u1_pose_blend_debug"):
            self.assertNotIn(rejected, MOUSELOOK)
        start = MOUSELOOK.index("static ABI void *u1_zoom_update")
        end = MOUSELOOK.index("/* A cover camera:", start)
        region = MOUSELOOK[start:end]
        self.assertIn("u1_zoom.current_newest = params[8] != 0;", region)
        self.assertIn("u1_zoom.older_seen_prev = u1_zoom.older_seen_this;", region)
        self.assertIn("int runtime_mouselook_aim_stick(void)", region)
        self.assertIn("u1_zoom.direct_ready = u1_zoom.aiming_prev && u1_zoom.older_seen_this == 0;", region)
        self.assertIn("int runtime_mouselook_aim_direct(void)", region)
        start = MOUSELOOK.index("static ABI void *u1_aim_input")
        end = MOUSELOOK.index("/* A cover camera:", start)
        aim = MOUSELOOK[start:end]
        self.assertIn("const unsigned char *cam = controller - 0xa50;", aim)
        self.assertIn("u1_zoom.older_seen_this = 1;", aim)
        self.assertIn("u1_press.held = 0;", aim)
        self.assertIn("if (!u1_zoom.direct_ready)", aim)
        self.assertIn("u1_zoom.older_seen_this = 1;", MOUSELOOK)
        follow = MOUSELOOK[MOUSELOOK.index("static ABI void *u1_follow_camera_input"):
                          MOUSELOOK.index("/* gow3 1 Nov 2026 (near walls", MOUSELOOK.index("static ABI void *u1_follow_camera_input"))]
        self.assertIn("u1_zoom_mark_older();", follow)
        cover = MOUSELOOK[MOUSELOOK.index("static ABI void *u1_cover_camera_input"):
                          MOUSELOOK.index("/* gow3 24 Oct 2026: direct mouse aim and cover cameras")]
        self.assertIn("if (runtime_pad_aim_held()) u1_zoom_mark_older();", cover)
        pad = (ROOT / "gow3_pc" / "src" / "runtime_pad.c").read_text(encoding="utf-8")
        self.assertIn("int runtime_mouselook_aim_stick(void);", pad)
        self.assertIn("int runtime_mouselook_aim_direct(void);", pad)
        self.assertIn("const int aiming=(d->buttons & BTN_L2) || d->l2>30;", pad)
        self.assertIn("if (aiming && runtime_mouselook_aim_stick()) history=0;", pad)
        self.assertIn("if (aiming && runtime_mouselook_aim_stick()) {", pad)
        self.assertIn("if (aiming && runtime_mouselook_aim_direct()) {", pad)
        self.assertIn("history=15;", pad)
        self.assertIn("const float per_count=0.0011f*sensitivity;", pad)
        self.assertIn("float yaw_deg=dx_eff*per_count*57.29578f;", pad)
        self.assertIn("runtime_mouselook_u1_set_stick_target(yaw_deg,pitch_deg,px,py);", pad)
        self.assertIn("u1_native_stick_process(rx,ry,runtime_mouselook_u1_stick_curve(),&px,&py);", pad)
        self.assertIn("seen_calls=gow3gpu_mouse_look_calls();", pad)
        self.assertIn("gow3gpu_mouse_look_pause(1);", pad)
        self.assertIn("runtime_mouselook_u1_set_stick_target(float yaw_deg, float pitch_deg, float px, float py)", MOUSELOOK)
        self.assertIn("u1_target_yaw_deg", MOUSELOOK)
        self.assertIn("u1_target_px", MOUSELOOK)
        self.assertIn("cam + 0xa50 + 0xcc8", MOUSELOOK)
        self.assertIn("cam + 0xa50 + 0xccc", MOUSELOOK)
        self.assertIn("image + 0xa4cb10", MOUSELOOK)
        mouse = (ROOT / "gow3_pc" / "gpu" / "shim" / "gow3_mouse.cpp").read_text(encoding="utf-8")
        self.assertIn("std::atomic<bool> captured{false};", mouse)
        self.assertIn("if (look_paused) {", mouse)
        self.assertIn("look_x = look_y = 0;", mouse)
        self.assertIn("if (!SDL_SetWindowRelativeMouseMode(window, want))", mouse)


if __name__ == "__main__":
    unittest.main()
