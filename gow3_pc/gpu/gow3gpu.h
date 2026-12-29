/* C interface of the GPU library (gpu/): shadPS4's Liverpool/Vulkan video core,
 * GnmDriver, VideoOut and kernel event queues, adapted to the native loader. */
#ifndef GOW3GPU_H
#define GOW3GPU_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *title;          /* window title */
    const char *serial;         /* CUSA id, names the pipeline cache */
    const char *user_dir;       /* pipeline cache/logs directory */
    uint32_t sdk_version;       /* from the eboot's procparam */
    uint32_t psf_attributes;    /* param.sfo ATTRIBUTE */
    int32_t width, height;      /* initial window size */
} Gow3GpuConfig;
/* Registers kernel event queues (needed with or without graphics). */
void gow3gpu_register_kernel(void);
/* Creates window, Vulkan device, presenter and GPU command processor. */
int gow3gpu_init(const Gow3GpuConfig *config);
/* Function for an imported NID ("NID#lib#mod"), or 0 when the GPU library does not provide it. */
uintptr_t gow3gpu_resolve(const char *scoped_nid);
/* Called first by the loader's SIGSEGV handler: 1 when a GPU page-tracking fault was handled. */
int gow3gpu_handle_fault(void *ucontext, void *address);
/* GOW3_WRITE_LOG=1: prints the logged GPU-side writes to guest memory near the fault. */
void gow3gpu_dump_guest_writes(void *ucontext);
/* The fatal fault handler, before the process ends: a fault on a pipeline cache warm-up thread
 * (a graphics driver crash building a cached pipeline) leaves a mark in the cache folder, and
 * the next start rebuilds the cache instead of crashing on the same pipeline again. */
void gow3gpu_note_fatal_fault(void);
/* Crash-time report for graphics failures (Vulkan device lost, GPU library assertions): the
 * runtime registers its crash reporter here (probe.c); GPU code calls the report function with
 * a short reason before the process stops. No reporter registered (unit tests): only the log. */
void gow3gpu_set_crash_reporter(void (*reporter)(const char *reason));
void gow3gpu_report_graphics_failure(const char *reason);
/* Keyboard text entry through the game window (IME dialog). begin returns 0 when
 * no window exists; poll returns 0 typing, 1 confirmed, 2 cancelled (UTF-8 text). */
int gow3gpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8);
int gow3gpu_text_input_poll(char *out_utf8, uint64_t size);
/* A list for the player to choose from, drawn over the game (save list). images: a PNG path per
 * item drawn beside it (NULL array or entry: none). begin: 0 when no window exists.
 * deletable_from: the first entry the player may delete (Delete / Triangle twice), -1: none.
 * poll: -1 while open, -2 cancelled, <= -3 entry -3 - result deleted, else the chosen index. */
int gow3gpu_choice_begin(const char *title, const char *const *items, const char *const *images, int count, int focus,
                         int deletable_from);
int gow3gpu_choice_poll(void);
/* Trophies (gow3_trophies.cpp): the running game's list (its trophy pack, a host path; the list
 * number 1-3; 128 earned flags), then each newly earned trophy, shown as a popup. */
void gow3gpu_trophy_list(const char *pack_path, int list, const uint32_t earned[4]);
void gow3gpu_notice(const char *title, const char *text); /* a popup like a trophy's, without picture or sound */
void gow3gpu_trophy_earned(int id, int popup); /* popup 0: RecompLauncher shows it */
/* uc2mp: the multiplayer match loading screen drawn over the game (title: mode, map: its name,
 * rules: one line, picture: a PNG path or NULL), until called with active 0. */
void gow3gpu_match_loading(int active, const char *title, const char *map, const char *rules,
                           const char *picture);
/* 1 while the in-game settings menu is open: the game's pad input is held neutral. */
int gow3gpu_overlay_captures_input(void);
/* Low-latency input hook (runtime_pad.c, before sampling input): NVIDIA Reflex sleeps once
 * when a frame was presented; AMD Anti-Lag marks the INPUT stage of the current frame. */
void gow3gpu_reflex_sleep(void);
/* The game window is the foreground window (Windows): the gamepad is read only then. */
int gow3gpu_window_foreground(void);
/* Mouse movement since the last call (pixels) and held sources (bit 0 left, 1 middle, 2 right,
 * 3 X1, 4 X2, 5 wheel up, 6 wheel down); returns 1 while the mouse is captured (gow3_mouse.h). */
int gow3gpu_mouse_take(float *dx, float *dy, unsigned *buttons);
int gow3gpu_mouse_take_look(float *dx, float *dy);
int gow3gpu_mouse_look_recent(void);
/* 20 Oct 2026: camera hook calls so far, and whether hooks get the mouse (0) or not (1). */
unsigned gow3gpu_mouse_look_calls(void);
/* The last picture of the game in play (gow3_thumbnail.h) written as a PNG for the save list;
 * 1 when written, 2 when the game is not in play now (the next picture once it is, within 10
 * minutes), 0 when it could not be written. */
int gow3gpu_thumbnail_save(const char *path);
/* Options was pressed (runtime_pad.c): the picture now is kept for a save made from the save list. */
void gow3gpu_thumbnail_pause(void);
void gow3gpu_mouse_look_pause(int paused);
void gow3gpu_mouse_inject(float dx, float dy);
/* Button prompts (gow3_prompts.cpp): per PS4 button a label. Set 0, keyboard and mouse: its key
 * ("SPACE", "F", UTF-8 arrows) or mouse source ("@LMB" "@RMB" "@MMB" "@X1" "@X2" "@WHEELUP"
 * "@WHEELDOWN"; "@MOUSE" for GOW3_PROMPT_RS_UP: the mouse moves the camera). Set 1, controllers
 * other than PlayStation ones: "#A" "#B" "#X" "#Y" "#LB" "#RB" "#LT" "#RT" "#LS" "#RS" "#MENU"
 * "#VIEW" "#DPAD_UP" "#DPAD_DOWN" "#DPAD_LEFT" "#DPAD_RIGHT"; Nintendo Switch Pro pads use
 * "#NL" "#NR" "#ZL" "#ZR" "#PLUS" "#MINUS". "" keeps the PlayStation icon. set_device: 0 the
 * game's PlayStation icons, 1 keyboard and mouse (set 0), 2 another controller (set 1). */
enum {
    GOW3_PROMPT_CROSS, GOW3_PROMPT_CIRCLE, GOW3_PROMPT_SQUARE, GOW3_PROMPT_TRIANGLE,
    GOW3_PROMPT_L1, GOW3_PROMPT_R1, GOW3_PROMPT_L2, GOW3_PROMPT_R2, GOW3_PROMPT_L3, GOW3_PROMPT_R3,
    GOW3_PROMPT_OPTIONS, GOW3_PROMPT_TOUCHPAD,
    GOW3_PROMPT_UP, GOW3_PROMPT_DOWN, GOW3_PROMPT_LEFT, GOW3_PROMPT_RIGHT,
    GOW3_PROMPT_LS_UP, GOW3_PROMPT_LS_LEFT, GOW3_PROMPT_LS_DOWN, GOW3_PROMPT_LS_RIGHT,
    GOW3_PROMPT_RS_UP, GOW3_PROMPT_RS_LEFT, GOW3_PROMPT_RS_DOWN, GOW3_PROMPT_RS_RIGHT,
    GOW3_PROMPT_COUNT
};
void gow3gpu_prompts_set_labels(int set, const char *const *labels, int count);
void gow3gpu_prompts_set_device(int device);
/* Controls: the in-game menu's Controls tab and the launcher's, kept in the settings file
 * (gow3_settings.h; GOW3_PAD_MAP, GOW3_KEY_MAP, GOW3_MOUSE_MAP, GOW3_MOUSE, GOW3_MOUSE_SENS,
 * GOW3_MOUSE_INVERT, GOW3_GYRO, GOW3_GYRO_SENS, GOW3_GYRO_VERTICAL, GOW3_GYRO_INVERT,
 * GOW3_GYRO_DEADZONE, GOW3_GYRO_SMOOTHING, GOW3_PROMPTS and GOW3_STICK_SPEED override the
 * file at start). The pad (src/runtime_pad.c) reapplies them when
 * the generation changes. Maps in runtime_pad.c's syntax on top of its defaults ("" = the
 * defaults). prompts: -1 auto, 0 PlayStation, 1 keyboard, 2 Xbox, 3 the connected controller's.
 * stick_speed: controller camera and aim speed. gyro: gyro aiming on a controller with a gyro
 * sensor (off by default), adding to the right stick only while aiming with a gun (the Aim
 * action's button from Controls, L2/LT by default); gyro_sens: horizontal sensitivity
 * (1.0 = 100%: four times the controller's own turn, the old 400%; up to 5.0 = 500%, the old
 * 2000%), gyro_vertical: up/down speed compared with left/right, gyro_invert: invert up/down,
 * gyro_deadzone: angular rate in rad/s ignored as noise, gyro_smoothing: 0..0.9 (time constant
 * = smoothing * 100 ms). */
typedef struct {
    char pad_map[1024], key_map[2048], mouse_map[512];
    int mouse, mouse_invert, prompts;
    float mouse_sens, stick_speed;
    int gyro, gyro_invert;
    float gyro_sens, gyro_vertical, gyro_deadzone, gyro_smoothing;
} Gow3Controls;
unsigned gow3gpu_controls_generation(void);
void gow3gpu_controls_get(Gow3Controls *out);
/* Live values for the camera hooks (src/runtime_mouselook.c). */
float gow3gpu_controls_mouse_sens(void);
/* gow3 20 Oct 2026: while aiming (times mouse_sens), up/down compared with left/right, invert left/right. */
float gow3gpu_controls_mouse_aim_sens(void);
float gow3gpu_controls_mouse_vertical(void);
int gow3gpu_controls_mouse_invert_x(void);
int gow3gpu_controls_vibration(void);
int gow3gpu_controls_mouse_invert(void);
float gow3gpu_controls_stick_speed(void);
/* The games' draw and shadow distances (menu Image tab, percent of the game's own;
 * src/runtime_gamesettings.c). */
int gow3gpu_settings_fade_distance(void);
int gow3gpu_settings_sun_shadow_distance(void);
int gow3gpu_settings_light_shadow_distance(void);
/* Number of symbols registered by the vendored libraries (diagnostics). */
unsigned gow3gpu_symbol_count(void);
#ifdef __cplusplus
}
#endif
#endif
