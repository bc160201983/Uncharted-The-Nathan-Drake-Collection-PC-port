/* Gyro aiming math (src/runtime_gyro.h): mapping, calibration, dead zone, smoothing, activation. */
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
    gyro_aim_vector(&cfg, 0.0f, -1.0f, &x, &y);
    assert(x > 0.2f && near(y, 0.0f, 1e-6f));
    gyro_aim_vector(&cfg, 0.0f, 1.0f, &x, &y);
    assert(x < -0.2f && near(y, 0.0f, 1e-6f));
    /* SDL pitch is positive when the top tips toward the player (aiming up): stick Y negative. */
    gyro_aim_vector(&cfg, 1.0f, 0.0f, &x, &y);
    assert(y < -0.2f && near(x, 0.0f, 1e-6f));
    gyro_aim_vector(&cfg, -1.0f, 0.0f, &x, &y);
    assert(y > 0.2f && near(x, 0.0f, 1e-6f));

    GyroConfig inverted = cfg;
    inverted.invert = 1;
    gyro_aim_vector(&inverted, 1.0f, 0.0f, &x, &y);
    assert(y > 0.2f);

    GyroConfig fast = cfg;
    fast.sens = 2.0f;
    float fx = 0, fy = 0;
    gyro_aim_vector(&fast, 0.0f, -1.0f, &fx, &fy);
    assert(fx > x * 1.5f);

    GyroConfig tall = cfg;
    tall.vertical = 2.0f;
    gyro_aim_vector(&tall, 1.0f, 0.0f, &fx, &fy);
    gyro_aim_vector(&cfg, 1.0f, 0.0f, &x, &y);
    const float base_y = y;
    assert(fy < base_y * 1.4f);

    /* Combined tilt follows the radial curve; very fast turns saturate at full deflection. */
    gyro_aim_vector(&cfg, 1.0f, -1.0f, &x, &y);
    assert(x > 0.0f && y < 0.0f && hypotf(x, y) <= 1.001f && hypotf(x, y) > 0.4f);
    gyro_aim_vector(&cfg, 0.0f, -100.0f, &x, &y);
    assert(x > 0.0f && near(hypotf(x, y), 1.0f, 1e-4f));
    gyro_aim_vector(&cfg, 0.0f, 0.0f, &x, &y);
    assert(x == 0.0f && y == 0.0f);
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
    assert(x > 0.02f && fabsf(y) < 0.1f);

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

static void test_smoothing_and_activation(void) {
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
    gyro_filter_sample(&plain, &cfg, 0.0f, -1.0f, t, 1, &px, &py);
    gyro_filter_sample(&smooth, &slow, 0.0f, -1.0f, t, 1, &sx, &sy);
    assert(px > sx && sx > 0.0f);
    /* It catches up. */
    for (int i = 0; i < 60; ++i) {
        t += 16667;
        gyro_filter_sample(&plain, &cfg, 0.0f, -1.0f, t, 1, &px, &py);
        gyro_filter_sample(&smooth, &slow, 0.0f, -1.0f, t, 1, &sx, &sy);
    }
    assert(near(px, sx, 0.02f));
    /* Not active: no aim and the smoothing restarts. */
    t += 16667;
    gyro_filter_sample(&plain, &cfg, 0.0f, -1.0f, t, 0, &px, &py);
    assert(px == 0.0f && py == 0.0f);
    t += 16667;
    gyro_filter_sample(&plain, &cfg, 0.0f, -1.0f, t, 1, &px, &py);
    assert(px > 0.0f);

    assert(gyro_activation_met(GYRO_ACTIVATION_ALWAYS, 0, 0, 0, 0));
    assert(!gyro_activation_met(GYRO_ACTIVATION_AIM, 0, 1, 1, 1));
    assert(gyro_activation_met(GYRO_ACTIVATION_AIM, 1, 0, 0, 0));
    assert(!gyro_activation_met(GYRO_ACTIVATION_FIRE, 1, 0, 0, 0));
    assert(gyro_activation_met(GYRO_ACTIVATION_FIRE, 0, 1, 0, 0));
    assert(gyro_activation_met(GYRO_ACTIVATION_L3, 0, 0, 1, 0));
    assert(gyro_activation_met(GYRO_ACTIVATION_R3, 0, 0, 0, 1));
    assert(!gyro_activation_met(GYRO_ACTIVATION_R3, 1, 1, 1, 0));
}

int main(void) {
    test_mapping();
    test_calibration_and_deadzone();
    test_smoothing_and_activation();
    puts("PASS: gyro mapping, calibration, dead zone, smoothing, activation");
    return 0;
}
