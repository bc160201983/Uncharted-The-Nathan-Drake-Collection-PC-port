/* Gyro aiming math for runtime_pad.c and its tests. Pure C (no SDL): the pad reads SDL's
 * gyro sensor (radians per second, SDL_SENSOR_GYRO) and passes the rates here. Gyro aiming
 * only applies while the player is aiming with a gun (the Aim action's button: L2/LT by default
 * or its binding in Controls); the pad gates it on runtime_pad_aim_held().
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
/* Camera turn at full right-stick deflection assumed: with the 0.85 curve (0.85^1.5 = 0.783)
 * and about 200 degrees/s (3.49 rad/s) at full stick, a normalized turn of 1 turns the camera
 * at 2.74 rad/s. GYRO_BASE_GAIN is the strength at displayed sensitivity 100%: 4x the
 * controller's own turn (what 400% gave before the sensitivity recalibration), so 200% is the
 * old 800% and the 500% maximum is the old 2000%. */
#define GYRO_FULL_STICK_RATE 2.74f
#define GYRO_BASE_GAIN 4.0f

/* Auto-calibration at enable/connect: average this many quiet readings (|rate| below
 * GYRO_CALIBRATION_MAX_RATE rad/s) into the zero-rate bias. While the user moves the controller
 * faster than that the count starts over. */
#define GYRO_CALIBRATION_SAMPLES 20
#define GYRO_CALIBRATION_MAX_RATE 0.5f

typedef struct {
    float sens;       /* horizontal sensitivity: 1.0 = 100% = 4x (GYRO_BASE_GAIN) */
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

/* Radian rates to a right-stick deflection (each axis -1..1) with the games' curve. */
static inline void gyro_aim_vector(const GyroConfig *cfg, float pitch_rate, float yaw_rate,
                                   float *out_x, float *out_y) {
    *out_x = 0.0f;
    *out_y = 0.0f;
    const float sens = (cfg->sens > 0.0f ? cfg->sens : 1.0f) * GYRO_BASE_GAIN;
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

/* GameSir PlayStation-mode controllers (G7 Pro 8K (PS), USB 3537:0575) expose a
 * DualShock 4-style input report with report id 0x12 on their vendor HID interface
 * (usage page 0xFFF0). SDL 3.4's PS4 driver only matches Sony VID/PID and report id 0x01,
 * and has no GameSir driver (that arrived after 3.4), so the pad's gyro is read directly.
 * The gyro fields sit at the DS4 offsets (13..18); the default DS4 scale is 1/16 deg/s. */
#define GYRO_GAMESIR_REPORT_ID 0x12
#define GYRO_GAMESIR_REPORT_SIZE 25
static inline int gyro_gamesir_report(const uint8_t *report, int size, float *pitch_rate,
                                      float *yaw_rate) {
    if (!report || size < GYRO_GAMESIR_REPORT_SIZE || report[0] != GYRO_GAMESIR_REPORT_ID) {
        return 0;
    }
    const int16_t gx = (int16_t)(uint16_t)(report[13] | (report[14] << 8));
    const int16_t gy = (int16_t)(uint16_t)(report[15] | (report[16] << 8));
    const float scale = 3.14159265358979f / 180.0f / 16.0f;
    *pitch_rate = (float)gx * scale;
    *yaw_rate = (float)gy * scale;
    return 1;
}

/* Filters one gyro reading (pitch, yaw in rad/s at now_us) and returns the stick deflection.
 * Calibrates the bias on the first quiet readings, tracks slow bias drift while still, and
 * applies the radial noise dead zone and smoothing while aiming. `aiming` false (runtime_pad_aim_held:
 * the Aim action not held, so not aiming with a gun) emits no deflection and clears the smoothing
 * so the next aim starts from rest; the bias is still tracked. */
static inline void gyro_filter_sample(GyroFilter *f, const GyroConfig *cfg, float pitch_rate,
                                      float yaw_rate, uint64_t now_us, int aiming,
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
     * follow it slowly; faster when not aiming. Readings above it never move the bias, so a
     * deliberate turn is not cancelled. With the dead zone off (rest 0) only the initial
     * calibration sets the bias. */
    if (magnitude < rest) {
        const float tau = aiming ? 3.0f : 0.5f;
        const float blend = dt / (dt + tau);
        f->bias_pitch += pitch * blend;
        f->bias_yaw += yaw * blend;
        pitch = pitch_rate - f->bias_pitch;
        yaw = yaw_rate - f->bias_yaw;
        magnitude = sqrtf(pitch * pitch + yaw * yaw);
    }
    if (!aiming) {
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

/* GameSir HID gyro fallback (runtime_pad.c). SDL 3.4.x has no GameSir HIDAPI driver, so a
 * GameSir pad exposes no SDL_SENSOR_GYRO (the G7 Pro 8K in PS mode is VID 0x3537 PID 0x0575).
 * The port opens the HID collection itself and parses the same report layout as SDL main's
 * GameSir driver: after an optional report ID 0x43 and the 0xA1 0xC8 gamepad header, payload
 * bytes 20-25 are gyro X/Y/Z as signed 16-bit big-endian, scale (1/16) * (pi/180) rad/s per LSB.
 * Axis convention matches SDL_SENSOR_GYRO: values[0] pitch around X, values[1] yaw around Y. */
#define GAMESIR_VENDOR_ID 0x3537u
#define GAMESIR_GYRO_SCALE ((1.0f / 16.0f) * (3.14159265358979323846f / 180.0f))
static inline int gamesir_is_supported_vid_pid(uint16_t vid, uint16_t pid) {
    if (vid != GAMESIR_VENDOR_ID) return 0;
    return pid == 0x0575u || pid == 0x10b8u || pid == 0x1022u || pid == 0x103cu;
}
/* Parses one HID input report; returns 1 and writes pitch/yaw in rad/s when it is a GameSir
 * gamepad report with the IMU payload (accepts with or without the 0x43 report ID byte). */
static inline int gamesir_gyro_parse(const uint8_t *data, int size, float *pitch, float *yaw) {
    if (!data || size < 2) return 0;
    int offset;
    if (size >= 3 && data[0] == 0x43 && data[1] == 0xA1 && data[2] == 0xC8) {
        offset = 3;
    } else if (data[0] == 0xA1 && data[1] == 0xC8) {
        offset = 2;
    } else {
        return 0;
    }
    if (size - offset < 26) return 0;
    const uint8_t *p = data + offset;
    const int16_t gx = (int16_t)(((uint16_t)p[20] << 8) | p[21]);
    const int16_t gy = (int16_t)(((uint16_t)p[22] << 8) | p[23]);
    if (pitch) *pitch = (float)gx * GAMESIR_GYRO_SCALE;
    if (yaw) *yaw = (float)gy * GAMESIR_GYRO_SCALE;
    return 1;
}

#endif
