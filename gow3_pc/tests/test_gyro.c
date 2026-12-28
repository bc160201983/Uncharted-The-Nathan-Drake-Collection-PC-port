/* Gyro aiming math (src/runtime_gyro.h): mapping, calibration, dead zone, smoothing, aim gate. */
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../src/runtime_gyro.h"

static int near(float a, float b, float tolerance) { return fabsf(a - b) <= tolerance; }

static void test_mapping(void) {
    const GyroConfig cfg = {.sens = 1.0f, .vertical = 1.0f, .deadzone = 0.0f, .smoothing = 0.0f,
                            .invert = 0};
    float x = 0, y = 0;
    /* SDL yaw is counter-clockwise from above: turning right is negative yaw, aim right is +X. */
    gyro_aim_vector(&cfg, 0.0f, -0.1f, &x, &y);
    assert(x > 0.2f && near(y, 0.0f, 1e-6f));
    const float base_x = x;
    gyro_aim_vector(&cfg, 0.0f, 0.1f, &x, &y);
    assert(x < -0.2f && near(y, 0.0f, 1e-6f));
    /* SDL pitch is positive when the top tips toward the player (aiming up): stick Y negative. */
    gyro_aim_vector(&cfg, 0.1f, 0.0f, &x, &y);
    assert(y < -0.2f && near(x, 0.0f, 1e-6f));
    const float base_y = y;
    gyro_aim_vector(&cfg, -0.1f, 0.0f, &x, &y);
    assert(y > 0.2f && near(x, 0.0f, 1e-6f));

    GyroConfig inverted = cfg;
    inverted.invert = 1;
    gyro_aim_vector(&inverted, 0.1f, 0.0f, &x, &y);
    assert(y > 0.2f);

    GyroConfig fast = cfg;
    fast.sens = 2.0f;
    float fx = 0, fy = 0;
    gyro_aim_vector(&fast, 0.0f, -0.1f, &fx, &fy);
    assert(fx > base_x * 1.2f);

    GyroConfig tall = cfg;
    tall.vertical = 2.0f;
    gyro_aim_vector(&tall, 0.1f, 0.0f, &fx, &fy);
    assert(fy < base_y * 1.2f);

    /* Combined tilt follows the radial curve; very fast turns saturate at full deflection. */
    gyro_aim_vector(&cfg, 0.1f, -0.1f, &x, &y);
    assert(x > 0.0f && y < 0.0f && hypotf(x, y) <= 1.001f && hypotf(x, y) > 0.4f);
    gyro_aim_vector(&cfg, 0.0f, -100.0f, &x, &y);
    assert(x > 0.0f && near(hypotf(x, y), 1.0f, 1e-4f));
    gyro_aim_vector(&cfg, 0.0f, 0.0f, &x, &y);
    assert(x == 0.0f && y == 0.0f);
}

/* The gyro mapping before the sensitivity recalibration: 4.0 was displayed as 400%. */
static void old_aim_vector(const GyroConfig *cfg, float old_sens, float pitch_rate, float yaw_rate,
                           float *out_x, float *out_y) {
    *out_x = 0.0f;
    *out_y = 0.0f;
    const float vertical = cfg->vertical > 0.0f ? cfg->vertical : 1.0f;
    const float sign = cfg->invert ? -1.0f : 1.0f;
    const float x = -yaw_rate * old_sens / GYRO_FULL_STICK_RATE;
    const float y = -pitch_rate * old_sens * vertical * sign / GYRO_FULL_STICK_RATE;
    const float magnitude = sqrtf(x * x + y * y);
    if (magnitude < 1e-6f) return;
    const float clamped = magnitude > 1.0f ? 1.0f : magnitude;
    const float shaped = powf(clamped, 2.0f / 3.0f);
    float out = GYRO_STICK_DEADZONE + GYRO_STICK_WIDTH * shaped;
    if (out > 1.0f) out = 1.0f;
    *out_x = x / magnitude * out;
    *out_y = y / magnitude * out;
}

/* Recalibration: 100% is what 400% was, 200% what 800% was, up to 500% (the old 2000%). */
static void test_sensitivity_gain(void) {
    assert(near(GYRO_BASE_GAIN, 4.0f, 1e-6f));
    const GyroConfig base = {.sens = 1.0f, .vertical = 1.0f, .deadzone = 0.0f, .smoothing = 0.0f,
                             .invert = 0};
    GyroConfig c100 = base, c200 = base, c500 = base;
    c200.sens = 2.0f;
    c500.sens = 5.0f;
    const float pitch = 0.05f, yaw = -0.10f;
    float x = 0, y = 0, ox = 0, oy = 0;
    gyro_aim_vector(&c100, pitch, yaw, &x, &y);
    old_aim_vector(&base, 4.0f, pitch, yaw, &ox, &oy);
    assert(near(x, ox, 1e-5f) && near(y, oy, 1e-5f));
    gyro_aim_vector(&c200, pitch, yaw, &x, &y);
    old_aim_vector(&base, 8.0f, pitch, yaw, &ox, &oy);
    assert(near(x, ox, 1e-5f) && near(y, oy, 1e-5f));
    gyro_aim_vector(&c500, pitch, yaw, &x, &y);
    old_aim_vector(&base, 20.0f, pitch, yaw, &ox, &oy);
    assert(near(x, ox, 1e-5f) && near(y, oy, 1e-5f));
    /* The 500% maximum reaches full deflection at a modest turn rate; 100% is clearly above
     * the old 100%. */
    gyro_aim_vector(&c500, 0.0f, -0.5f, &x, &y);
    assert(x > 0.0f && near(hypotf(x, y), 1.0f, 1e-4f));
    gyro_aim_vector(&c100, 0.0f, -0.1f, &x, &y);
    old_aim_vector(&base, 1.0f, 0.0f, -0.1f, &ox, &oy);
    assert(x > ox + 0.05f);
}

static void test_calibration_and_deadzone(void) {
    GyroFilter f;
    gyro_filter_reset(&f);
    const GyroConfig cfg = {.sens = 1.0f, .vertical = 1.0f, .deadzone = 0.035f, .smoothing = 0.0f,
                            .invert = 0};
    uint64_t t = 1000000;
    float x = 1, y = 1;
    /* A resting controller with a constant sensor bias: calibration averages it and outputs 0. */
    for (int i = 0; i < GYRO_CALIBRATION_SAMPLES - 1; ++i) {
        gyro_filter_sample(&f, &cfg, 0.02f, -0.03f, t, 1, &x, &y);
        assert(!f.calibrated && x == 0.0f && y == 0.0f);
        t += 16667;
    }
    gyro_filter_sample(&f, &cfg, 0.02f, -0.03f, t, 1, &x, &y);
    assert(f.calibrated && near(f.bias_pitch, 0.02f, 1e-5f) && near(f.bias_yaw, -0.03f, 1e-5f));
    t += 16667;
    /* The bias itself (no real turn) is ignored after calibration. */
    for (int i = 0; i < 5; ++i) {
        gyro_filter_sample(&f, &cfg, 0.02f, -0.03f, t, 1, &x, &y);
        assert(x == 0.0f && y == 0.0f);
        t += 16667;
    }
    /* The same bias with a real right turn on top aims right. */
    gyro_filter_sample(&f, &cfg, 0.02f, -0.53f, t, 1, &x, &y);
    assert(x > 0.2f && near(y, 0.0f, 1e-4f));
    t += 16667;
    /* A rate below the dead zone is ignored even without the bias. */
    gyro_filter_sample(&f, &cfg, 0.0f, -0.02f, t, 1, &x, &y);
    assert(x == 0.0f && y == 0.0f);
    t += 16667;
    gyro_filter_sample(&f, &cfg, 0.0f, -0.2f, t, 1, &x, &y);
    assert(x > 0.2f && fabsf(y) < 0.2f);

    /* Moving during calibration restarts it. */
    GyroFilter moving;
    gyro_filter_reset(&moving);
    for (int i = 0; i < 5; ++i) gyro_filter_sample(&moving, &cfg, 0.0f, 0.0f, t, 1, &x, &y);
    assert(moving.calib_count == 5);
    gyro_filter_sample(&moving, &cfg, 0.0f, -1.0f, t, 1, &x, &y);
    assert(moving.calib_count == 0 && !moving.calibrated);
    for (int i = 0; i < GYRO_CALIBRATION_SAMPLES; ++i) {
        gyro_filter_sample(&moving, &cfg, 0.0f, 0.0f, t, 1, &x, &y);
        t += 16667;
    }
    assert(moving.calibrated && near(moving.bias_pitch, 0.0f, 1e-6f));
}

static void test_smoothing_and_aim_gate(void) {
    GyroFilter plain, smooth;
    gyro_filter_reset(&plain);
    gyro_filter_reset(&smooth);
    GyroConfig cfg = {.sens = 1.0f, .vertical = 1.0f, .deadzone = 0.03f, .smoothing = 0.0f, .invert = 0};
    GyroConfig slow = cfg;
    slow.smoothing = 0.5f; /* time constant 50 ms */
    uint64_t t = 1000000;
    float x = 0, y = 0, px = 0, py = 0, sx = 0, sy = 0;
    for (int i = 0; i < GYRO_CALIBRATION_SAMPLES; ++i) {
        gyro_filter_sample(&plain, &cfg, 0.0f, 0.0f, t, 1, &x, &y);
        gyro_filter_sample(&smooth, &slow, 0.0f, 0.0f, t, 1, &x, &y);
        t += 16667;
    }
    assert(plain.calibrated && smooth.calibrated);
    /* First step: the smoothed aim moves less than the direct one. */
    gyro_filter_sample(&plain, &cfg, 0.0f, -0.1f, t, 1, &px, &py);
    gyro_filter_sample(&smooth, &slow, 0.0f, -0.1f, t, 1, &sx, &sy);
    assert(px > sx && sx > 0.0f);
    /* It catches up. */
    for (int i = 0; i < 60; ++i) {
        t += 16667;
        gyro_filter_sample(&plain, &cfg, 0.0f, -0.1f, t, 1, &px, &py);
        gyro_filter_sample(&smooth, &slow, 0.0f, -0.1f, t, 1, &sx, &sy);
    }
    assert(near(px, sx, 0.02f));
    /* Not aiming: no deflection and the smoothing restarts. */
    t += 16667;
    gyro_filter_sample(&plain, &cfg, 0.0f, -0.1f, t, 0, &px, &py);
    assert(px == 0.0f && py == 0.0f);
    t += 16667;
    gyro_filter_sample(&plain, &cfg, 0.0f, -0.1f, t, 1, &px, &py);
    assert(px > 0.0f);
}

/* GameSir HID fallback report parsing (runtime_gyro.h): SDL 3.4.x has no GameSir driver, so the
 * port parses the SDL main GameSir report layout directly. Accepts with and without report ID. */
static void test_gamesir_parse(void) {
    assert(gamesir_is_supported_vid_pid(0x3537, 0x0575));
    assert(gamesir_is_supported_vid_pid(0x3537, 0x10b8));
    assert(gamesir_is_supported_vid_pid(0x3537, 0x1022));
    assert(gamesir_is_supported_vid_pid(0x3537, 0x103c));
    assert(!gamesir_is_supported_vid_pid(0x054c, 0x0ce6));
    assert(!gamesir_is_supported_vid_pid(0x3537, 0x0001));

    uint8_t report[64];
    memset(report, 0, sizeof(report));
    /* No report ID: A1 C8 then payload; gyro X/Y are payload bytes 20-21 / 22-23 big-endian.
     * Scale is (1/16) * (pi/180) rad/s per LSB. */
    report[0] = 0xA1; report[1] = 0xC8;
    report[2+20] = 0x01; report[2+21] = 0x00; /* gyro X = +256 LSB = +16 deg/s */
    report[2+22] = 0xFF; report[2+23] = 0x00; /* gyro Y = -256 LSB = -16 deg/s */
    float pitch = 0.0f, yaw = 0.0f;
    assert(gamesir_gyro_parse(report, 2 + 26, &pitch, &yaw));
    assert(near(pitch, 256.0f * GAMESIR_GYRO_SCALE, 1e-5f));
    assert(near(yaw, -256.0f * GAMESIR_GYRO_SCALE, 1e-5f));
    assert(near(pitch, 16.0f * 3.14159265f / 180.0f, 1e-5f));

    /* Windows HIDAPI report with report ID 0x43 prefix (SDL main accepts both). */
    uint8_t with_id[64];
    memset(with_id, 0, sizeof(with_id));
    with_id[0] = 0x43; with_id[1] = 0xA1; with_id[2] = 0xC8;
    with_id[3+20] = 0xFF; with_id[3+21] = 0x00;
    with_id[3+22] = 0x80; with_id[3+23] = 0x00; /* -32768 big-endian */
    assert(gamesir_gyro_parse(with_id, 3 + 26, &pitch, &yaw));
    assert(near(pitch, -256.0f * GAMESIR_GYRO_SCALE, 1e-5f));
    assert(near(yaw, -32768.0f * GAMESIR_GYRO_SCALE, 1e-3f));

    /* Short/other reports are rejected (the initial packet can lack the IMU payload). */
    assert(!gamesir_gyro_parse(report, 2 + 25, &pitch, &yaw));
    assert(!gamesir_gyro_parse(report, 1, &pitch, &yaw));
    report[0] = 0x02;
    assert(!gamesir_gyro_parse(report, sizeof(report), &pitch, &yaw));
    puts("PASS: GameSir HID gyro report parsing and id matching");
}

int main(void) {
    test_mapping();
    test_sensitivity_gain();
    test_calibration_and_deadzone();
    test_smoothing_and_aim_gate();
    test_gamesir_parse();
    puts("PASS: gyro mapping, sensitivity gain, calibration, dead zone, smoothing, aim gate, GameSir parse");
    return 0;
}
