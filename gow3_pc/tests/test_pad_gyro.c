/* Gyro aiming in the pad (src/runtime_pad.c): an SDL virtual controller with a gyro sensor
 * feeds samples through current_gamepad, SDL_GetGamepadSensorData and the right-stick injection.
 * No physical controller is needed; the SDL gamepad sensor path and the runtime's sampling are
 * the same as with real hardware. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../src/runtime_pad.c"

/* --- the GPU/UC2MP parts runtime_pad.c calls, replaced here --- */
static int capture;
int gow3gpu_overlay_captures_input(void) { return capture; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *name) {
    (void)table; (void)count; (void)name;
    return 0;
}
void runtime_uc2mp_diag(Uc2mpDiagSite site, const void *return_address) {
    (void)site; (void)return_address;
}
void runtime_uc2mp_tick_run(void) {}
void runtime_gamesettings_tick(void) {}
void runtime_mouselook_trace_pad(int direct, float stick_x, float stick_y) {
    (void)direct; (void)stick_x; (void)stick_y;
}
int gow3gpu_window_foreground(void) { return 1; }
int gow3gpu_mouse_take(float *dx, float *dy, unsigned *buttons) {
    *dx = 0; *dy = 0; *buttons = 0;
    return 0;
}
unsigned gow3gpu_mouse_look_calls(void) { return 0; }
void gow3gpu_mouse_look_pause(int paused) { (void)paused; }
void gow3gpu_mouse_inject(float dx, float dy) { (void)dx; (void)dy; }
void gow3gpu_thumbnail_pause(void) {}
void gow3gpu_reflex_sleep(void) {}
void gow3gpu_prompts_set_labels(int set, const char *const *labels, int count) {
    (void)set; (void)labels; (void)count;
}
void gow3gpu_prompts_set_device(int device) { (void)device; }
static Gow3Controls test_controls;
static unsigned test_generation;
unsigned gow3gpu_controls_generation(void) { return test_generation; }
void gow3gpu_controls_get(Gow3Controls *out) { *out = test_controls; }
float gow3gpu_controls_mouse_sens(void) { return 1.0f; }
float gow3gpu_controls_mouse_aim_sens(void) { return 1.0f; }
float gow3gpu_controls_mouse_vertical(void) { return 1.0f; }
int gow3gpu_controls_mouse_invert_x(void) { return 0; }
int gow3gpu_controls_vibration(void) { return 1; }
int gow3gpu_controls_mouse_invert(void) { return 0; }
float gow3gpu_controls_stick_speed(void) { return 1.0f; }

static bool SDLCALL test_sensors_enabled(void *userdata, bool enabled) {
    (void)userdata;
    (void)enabled;
    return true;
}
static SDL_VirtualJoystickSensorDesc gyro_sensor_desc = {.type = SDL_SENSOR_GYRO, .rate = 250.0f};
static SDL_VirtualJoystickDesc gyro_desc;

static SDL_JoystickID attach_gyro_pad(SDL_Joystick **joystick) {
    SDL_INIT_INTERFACE(&gyro_desc);
    gyro_desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    gyro_desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    gyro_desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    gyro_desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    gyro_desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    gyro_desc.name = "gow3 gyro test controller";
    gyro_desc.vendor_id = 0x1d50;
    gyro_desc.product_id = 0x6189;
    gyro_desc.nsensors = 1;
    gyro_desc.sensors = &gyro_sensor_desc;
    gyro_desc.SetSensorsEnabled = test_sensors_enabled;
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&gyro_desc);
    assert(id != 0);
    *joystick = SDL_OpenJoystick(id);
    assert(*joystick != NULL);
    return id;
}
static Uint64 sensor_time;
static void pump(void) {
    SDL_UpdateJoysticks();
    SDL_UpdateGamepads();
}
static void send_gyro(SDL_Joystick *joystick, float pitch, float yaw, float roll) {
    const float data[3] = {pitch, yaw, roll};
    sensor_time += 1000000; /* 1 ms in nanoseconds */
    assert(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, sensor_time, data, 3));
    pump();
}
static void set_axis(SDL_Joystick *joystick, SDL_GamepadAxis axis, Sint16 value) {
    assert(SDL_SetJoystickVirtualAxis(joystick, axis, value));
    pump();
}
static PadData read_pad(void) {
    PadData d;
    assert(pad_read_state(1, &d) == 0);
    return d;
}
static void use_controls(unsigned generation_delta) {
    test_generation += generation_delta;
}
static void defaults(Gow3Controls *c) {
    memset(c, 0, sizeof(*c));
    c->mouse = 0;
    c->prompts = -1;
    c->mouse_sens = 1.0f;
    c->stick_speed = 1.0f;
    c->gyro = 0;
    c->gyro_sens = 1.0f;
    c->gyro_vertical = 1.0f;
    c->gyro_deadzone = 0.0f;
    c->gyro_smoothing = 0.0f;
}

/* GitHub #469: holding a face button pulses for mash QTEs, then after QTE_HOLD_LATCH_US the
 * button stays continuously down so a long-press Interact completes. */
static void test_qte_hold_long_press(void) {
    static const uint32_t face[4]={BTN_CROSS,BTN_CIRCLE,BTN_SQUARE,BTN_TRIANGLE};
    uint64_t since[4]={0};
    uint32_t last=0;
    const uint64_t t0=2000000;
    /* Mash QTEs keep the 60 ms down / 60 ms up pulses before the latch threshold. */
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0,since,&last,1)==BTN_TRIANGLE);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+60000,since,&last,1)==0);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+120000,since,&last,1)==BTN_TRIANGLE);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+500000,since,&last,1)==BTN_TRIANGLE);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+540000,since,&last,1)==0);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+660000,since,&last,1)==0);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+720000,since,&last,1)==BTN_TRIANGLE);
    /* Held past the latch threshold: no more synthetic releases; the button stays down even at
     * an odd 60 ms phase that used to be an up phase. */
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+QTE_HOLD_LATCH_US+20000,since,&last,1)==BTN_TRIANGLE);
    for (uint64_t ms=QTE_HOLD_LATCH_US; ms<1600000; ms+=60000)
        assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+ms,since,&last,1)==BTN_TRIANGLE);
    assert(qte_hold_buttons(BTN_TRIANGLE|BTN_L1,face,t0+2000000,since,&last,1)==(BTN_TRIANGLE|BTN_L1));
    /* Release then press again starts a fresh mash pulse window. */
    assert(qte_hold_buttons(0,face,t0+2100000,since,&last,1)==0);
    assert(since[3]==0);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+2200000,since,&last,1)==BTN_TRIANGLE);
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+2260000,since,&last,1)==0);
    /* Turning the option off restores continuous physical state immediately. */
    assert(qte_hold_buttons(BTN_TRIANGLE,face,t0+2320000,since,&last,0)==BTN_TRIANGLE);
    assert(last==0 && since[3]==0);
}

int main(void) {
    test_qte_hold_long_press();
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, "0x1d50/0x6189");
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    defaults(&test_controls);
    use_controls(1);
    assert(pad_init() == 0 && pad_open(1, 0, 0, NULL) == 1);
    SDL_Joystick *joystick = NULL;
    SDL_JoystickID id = attach_gyro_pad(&joystick);
    pad_read_state(1, &(PadData){0});
    assert(gamepad != NULL);
    assert(SDL_GamepadHasSensor(gamepad, SDL_SENSOR_GYRO));

    /* Off by default: the sensor is not even enabled and tilting changes nothing. */
    assert(gyro_sensor == 0 && !SDL_GamepadSensorEnabled(gamepad, SDL_SENSOR_GYRO));
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    PadData d = read_pad();
    assert(d.right_x == 128 && d.right_y == 128);

    /* Enable, calibrate at rest (zeros), then tilt right: the right stick turns right. */
    test_controls.gyro = 1;
    use_controls(1);
    read_pad(); /* syncs controls and enables the sensor */
    assert(gyro_sensor == 1 && SDL_GamepadSensorEnabled(gamepad, SDL_SENSOR_GYRO));
    for (int i = 0; i < GYRO_CALIBRATION_SAMPLES + 2; ++i) {
        send_gyro(joystick, 0.0f, 0.0f, 0.0f);
        read_pad();
    }
    assert(gyro_filter.calibrated);
    /* The gyro only acts while the game's aim action is held (the button bound to Aim in
     * Controls, here L2/LT by default): not aiming, tilting changes nothing. */
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(!(d.buttons & BTN_L2) && d.right_x == 128 && d.right_y == 128);
    /* Firing (R2/RT) without aiming does not enable it. */
    set_axis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert((d.buttons & BTN_R2) && !(d.buttons & BTN_L2) && d.right_x == 128 && d.right_y == 128);
    set_axis(joystick, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    /* Hold the aim action: now tilting right turns the right stick. */
    set_axis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    send_gyro(joystick, 0.0f, 0.0f, 0.0f);
    d = read_pad();
    assert((d.buttons & BTN_L2) && d.right_x == 128 && d.right_y == 128);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x > 150 && d.right_y == 128);
    send_gyro(joystick, 0.0f, 0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x < 100 && d.right_y == 128);
    send_gyro(joystick, 0.8f, 0.0f, 0.0f);
    d = read_pad();
    assert(d.right_y < 100 && d.right_x == 128);
    send_gyro(joystick, -0.8f, 0.0f, 0.0f);
    d = read_pad();
    assert(d.right_y > 150 && d.right_x == 128);

    /* Invert up/down. */
    test_controls.gyro_invert = 1;
    use_controls(1);
    send_gyro(joystick, 0.8f, 0.0f, 0.0f);
    d = read_pad();
    assert(d.right_y > 150 && d.right_x == 128);
    test_controls.gyro_invert = 0;
    use_controls(1);

    /* Noise threshold: a slow turn below it is ignored, a faster one is not. */
    test_controls.gyro_deadzone = 0.2f;
    use_controls(1);
    send_gyro(joystick, 0.0f, -0.1f, 0.0f);
    d = read_pad();
    assert(d.right_x == 128);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x > 150);
    test_controls.gyro_deadzone = 0.0f;
    use_controls(1);

    /* Additive: gyro adds to a real right-stick deflection instead of replacing it. */
    set_axis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 20000);
    send_gyro(joystick, 0.0f, 0.0f, 0.0f);
    d = read_pad();
    const uint8_t stick_right = d.right_x;
    assert(stick_right > 180);
    send_gyro(joystick, 0.0f, 0.1f, 0.0f); /* gyro left, stick right: less right */
    d = read_pad();
    assert(d.right_x < stick_right && d.right_x > 128);
    set_axis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, 0);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x > 150);

    /* Releasing aim stops the gyro at once. */
    set_axis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x == 128 && d.right_y == 128);

    /* The aim action can be rebound in Controls (l2=rightshoulder): the gyro follows that
     * binding instead of the physical L2 trigger. */
    snprintf(test_controls.pad_map, sizeof(test_controls.pad_map), "l2=rightshoulder");
    use_controls(1);
    assert(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true));
    pump();
    send_gyro(joystick, 0.0f, 0.0f, 0.0f);
    d = read_pad();
    assert((d.buttons & BTN_L2) && d.right_x == 128 && d.right_y == 128);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x > 150);
    assert(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false));
    pump();
    test_controls.pad_map[0] = 0;
    use_controls(1);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x == 128 && d.right_y == 128);

    /* Disconnect: the sensor state and bias reset. Reconnect: enabled again and recalibrated. */
    SDL_CloseJoystick(joystick);
    assert(SDL_DetachVirtualJoystick(id));
    pump();
    d = read_pad();
    assert(gamepad == NULL && gyro_pad == NULL && gyro_sensor == 0 && !gyro_filter.calibrated);
    id = attach_gyro_pad(&joystick);
    d = read_pad();
    assert(gamepad != NULL && gyro_sensor == 1);
    for (int i = 0; i < GYRO_CALIBRATION_SAMPLES + 2; ++i) {
        send_gyro(joystick, 0.0f, 0.0f, 0.0f);
        read_pad();
    }
    assert(gyro_filter.calibrated);
    set_axis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MAX);
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert((d.buttons & BTN_L2) && d.right_x > 150);

    /* Turn gyro off again: the sensor is disabled and tilting no longer moves the camera. */
    test_controls.gyro = 0;
    use_controls(1);
    d = read_pad();
    assert(gyro_sensor == 0 && !SDL_GamepadSensorEnabled(gamepad, SDL_SENSOR_GYRO));
    send_gyro(joystick, 0.0f, -0.8f, 0.0f);
    d = read_pad();
    assert(d.right_x == 128);

    SDL_CloseJoystick(joystick);
    assert(SDL_DetachVirtualJoystick(id));
    if (gamepad) SDL_CloseGamepad(gamepad);
    SDL_Quit();
    puts("PASS: pad gyro sensor, calibration, aim gate, mapping, additive stick, reconnect");
    return 0;
}
