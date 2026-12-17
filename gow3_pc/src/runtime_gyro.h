/* Gyro aiming math for runtime_pad.c and its tests. Pure C (no SDL): the pad reads SDL's
 * gyro sensor (radians per second, SDL_SENSOR_GYRO) and passes the rates here.
 *
 * SDL's gyro axes: values[0] pitch around +X (positive: the top of the controller tips toward
 * the player, aiming up), values[1] yaw around +Y (positive: counter-clockwise seen from above,
 * turning left), values[2] roll around +Z (unused). The right stick is negative Y for up, as
 * SDL reports it (sample_mouse in runtime_pad.c drives the same axes), so yaw right and pitch up
 * become +X and -Y. */
#ifndef GOW3_RUNTIME_GYRO_H
#define GOW3_RUNTIME_GYRO_H

#include <math.h>
#include <stdint.h>
#include <string.h>

/* The games' own stick curve (sample_mouse in runtime_pad.c): the camera turns about
 * (deflection - 0.15)^1.5 of its full speed. Inverting that here makes the camera speed follow
 * the controller's angular speed instead of jumping at a stick dead zone. */
#define GYRO_STICK_DEADZONE 0.15f
#define GYRO_STICK_WIDTH 0.85f
/* Camera turn at full right-stick deflection assumed for sensitivity 100%: with the 0.85 curve
 * (0.85^1.5 = 0.783) and about 200 degrees/s (3.49 rad/s) at full stick, 100% is ~= 1:1: a
 * controller turn of N radians turns the aim camera by about N radians. */
#define GYRO_FULL_STICK_RATE 2.74f

/* Auto-calibration at enable/connect: average this many quiet readings (|rate| below
 * GYRO_CALIBRATION_MAX_RATE rad/s) into the zero-rate bias. While the user moves the controller
 * faster than that the count starts over. */
#define GYRO_CALIBRATION_SAMPLES 20
#define GYRO_CALIBRATION_MAX_RATE 0.5f

/* Gyro activation: 0 always, 1 while aiming (L2/LT), 2 while firing (R2/RT), 3 L3, 4 R3. */
enum { GYRO_ACTIVATION_ALWAYS = 0, GYRO_ACTIVATION_AIM = 1, GYRO_ACTIVATION_FIRE = 2,
       GYRO_ACTIVATION_L3 = 3, GYRO_ACTIVATION_R3 = 4, GYRO_ACTIVATION_COUNT };

typedef struct {
    float sens;       /* horizontal sensitivity multiplier, 1.0 = ~1:1 */
    float vertical;   /* up/down speed compared with left/right */
    float deadzone;   /* angular rate in rad/s ignored as noise */
    float smoothing;  /* 0..0.9; exponential time constant = smoothing * 100 ms */
    int invert;       /* invert up/down */
} GyroConfig;

typedef struct {
    int calibrated;
    int calib_count;
    float calib_pitch, calib_yaw;
    float bias_pitch, bias_yaw;
    float smooth_pitch, smooth_yaw;
    uint64_t last_us;
    int have_last;
} GyroFilter;

static inline void gyro_filter_reset(GyroFilter *f) {
    memset(f, 0, sizeof(*f));
}

static inline int gyro_activation_met(int activation, int aiming, int firing, int l3, int r3) {
    switch (activation) {
    case GYRO_ACTIVATION_AIM: return aiming != 0;
    case GYRO_ACTIVATION_FIRE: return firing != 0;
    case GYRO_ACTIVATION_L3: return l3 != 0;
    case GYRO_ACTIVATION_R3: return r3 != 0;
    case GYRO_ACTIVATION_ALWAYS:
    default: return 1;
    }
}

/* Radian rates to a right-stick deflection (each axis -1..1) with the games' curve. */
static inline void gyro_aim_vector(const GyroConfig *cfg, float pitch_rate, float yaw_rate,
                                   float *out_x, float *out_y) {
    *out_x = 0.0f;
    *out_y = 0.0f;
    const float sens = cfg->sens > 0.0f ? cfg->sens : 1.0f;
    const float vertical = cfg->vertical > 0.0f ? cfg->vertical : 1.0f;
    const float sign = cfg->invert ? -1.0f : 1.0f;
    const float x = -yaw_rate * sens / GYRO_FULL_STICK_RATE;
    const float y = -pitch_rate * sens * vertical * sign / GYRO_FULL_STICK_RATE;
    const float magnitude = sqrtf(x * x + y * y);
    if (magnitude < 1e-6f) {
        return;
    }
    const float clamped = magnitude > 1.0f ? 1.0f : magnitude;
    const float shaped = powf(clamped, 2.0f / 3.0f);
    float out = GYRO_STICK_DEADZONE + GYRO_STICK_WIDTH * shaped;
    if (out > 1.0f) {
        out = 1.0f;
    }
    *out_x = x / magnitude * out;
    *out_y = y / magnitude * out;
}

/* Filters one gyro reading (pitch, yaw in rad/s at now_us) and returns the stick deflection.
 * Calibrates the bias on the first quiet readings, tracks slow bias drift while still, applies
 * the radial noise dead zone, smoothing and activation. `active` false (activation not met)
 * clears the smoothing so the next activation starts from rest; the bias is still tracked. */
static inline void gyro_filter_sample(GyroFilter *f, const GyroConfig *cfg, float pitch_rate,
                                      float yaw_rate, uint64_t now_us, int active,
                                      float *out_x, float *out_y) {
    *out_x = 0.0f;
    *out_y = 0.0f;
    float dt = f->have_last ? (float)(now_us - f->last_us) * 1e-6f : 1.0f / 60.0f;
    if (dt < 0.001f) {
        dt = 0.001f;
    }
    if (dt > 0.1f) {
        dt = 0.1f;
    }
    f->last_us = now_us;
    f->have_last = 1;
    if (!f->calibrated) {
        const float rate = sqrtf(pitch_rate * pitch_rate + yaw_rate * yaw_rate);
        if (rate > GYRO_CALIBRATION_MAX_RATE) {
            f->calib_count = 0;
            f->calib_pitch = f->calib_yaw = 0.0f;
            return;
        }
        f->calib_pitch += pitch_rate;
        f->calib_yaw += yaw_rate;
        if (++f->calib_count >= GYRO_CALIBRATION_SAMPLES) {
            f->bias_pitch = f->calib_pitch / (float)f->calib_count;
            f->bias_yaw = f->calib_yaw / (float)f->calib_count;
            f->calibrated = 1;
        }
        return;
    }
    float pitch = pitch_rate - f->bias_pitch;
    float yaw = yaw_rate - f->bias_yaw;
    float magnitude = sqrtf(pitch * pitch + yaw * yaw);
    const float deadzone = cfg->deadzone > 0.0f ? cfg->deadzone : 0.0f;
    const float rest = fminf(deadzone, 0.06f);
    /* Bias drift: when the residual is quiet (inside the noise threshold, capped at 0.06 rad/s)
     * follow it slowly; faster when not active. Readings above it never move the bias, so a
     * deliberate turn is not cancelled. With the dead zone off (rest 0) only the initial
     * calibration sets the bias. */
    if (magnitude < rest) {
        const float tau = active ? 3.0f : 0.5f;
        const float blend = dt / (dt + tau);
        f->bias_pitch += pitch * blend;
        f->bias_yaw += yaw * blend;
        pitch = pitch_rate - f->bias_pitch;
        yaw = yaw_rate - f->bias_yaw;
        magnitude = sqrtf(pitch * pitch + yaw * yaw);
    }
    if (!active) {
        f->smooth_pitch = f->smooth_yaw = 0.0f;
        return;
    }
    if (magnitude <= deadzone) {
        f->smooth_pitch = f->smooth_yaw = 0.0f;
        return;
    }
    const float effective = magnitude - deadzone;
    pitch = pitch / magnitude * effective;
    yaw = yaw / magnitude * effective;
    const float tau = cfg->smoothing > 0.0f ? cfg->smoothing * 0.1f : 0.0f;
    const float blend = tau > 0.0f ? dt / (dt + tau) : 1.0f;
    f->smooth_pitch += (pitch - f->smooth_pitch) * blend;
    f->smooth_yaw += (yaw - f->smooth_yaw) * blend;
    gyro_aim_vector(cfg, f->smooth_pitch, f->smooth_yaw, out_x, out_y);
}

#endif
