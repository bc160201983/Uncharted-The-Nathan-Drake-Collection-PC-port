// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450
#extension GL_GOOGLE_include_directive : require

#include "hdr_common.glsl"

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;

// gow3: hdr 0 = SDR, 1 = the guest's own PQ image, 2 = HDR10 encode of the game's image.
layout (push_constant) uniform settings {
    float gamma;
    uint hdr;
    uint srgb_input;
    float game_nits;
    float peak_nits;
    float ui_nits;
    uint movie;
    float video_nits;
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
// PS4 display output transfer from the DCE regamma LUT math (shadPS4 "dce gamma", #5830).
// The game's gamma (sceVideoOutAdjustColor, clamped to 0.1..2.0) scales the sRGB exponent:
// p = gamma / 2.4. The old 1 / (2.4 + 1.0 - gamma) mapping compressed the range games actually
// use: Uncharted 3's Brightness slider passes gamma 1.2..0.8, which moved the exponent by only
// +/-0.035 instead of +/-0.083. The linear toe is joined to the power segment with matching value
// and slope at the sRGB cutoff, so the curve stays non-negative, continuous and increasing.
float transfer_offset(float p, float x0) {
    if (p >= 1.0) {
        return (p - 1.0) * x0;
    }
    return 1.0 / (1.0 / ((1.0 - p) * pow(x0, p)) - 1.0);
}

float transfer_y0(float p, float x0, float off) {
    if (p >= 1.0) {
        return pow((x0 + off) / (off + 1.0), p);
    }
    return (off + 1.0) * pow(x0, p) - off;
}

vec3 display_transfer(float p, float x0, vec3 x) {
    float off = transfer_offset(p, x0);
    float y0 = transfer_y0(p, x0, off);
    float slope = y0 / x0;
    vec3 xc = max(x, vec3(0.0));
    vec3 hi;
    if (p >= 1.0) {
        hi = pow((xc + off) / (off + 1.0), vec3(p));
    } else {
        hi = (off + 1.0) * pow(xc, vec3(p)) - off;
    }
    return mix(slope * xc, hi, greaterThanEqual(xc, vec3(x0)));
}

vec3 gamma(vec3 rgb) {
    float g = clamp(pp.gamma, 0.1, 2.0);
    return display_transfer(g / 2.4, cutoff, rgb);
}

// Exact inverse of the sRGB transfer, for buffers that are sRGB encoded but must be sampled
// through a UNORM view because Vulkan has no sRGB variant of the 10-bit format.
vec3 degamma(vec3 rgb) {
    return mix(
        pow(max(rgb + b, 0.0) / a, vec3(2.4)),
        rgb / d,
        lessThan(rgb, vec3(d * cutoff))
    );
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr == 1u) {
        color = color_linear;
    } else if (pp.hdr == 2u) {
        // Recover the linear UI-white value from the display buffer's sRGB storage, then encode
        // HDR10 (BT.2020 PQ) at the configured paper white, clamped to peak.
        vec3 stored = pp.srgb_input != 0u ? color_linear.rgb : SrgbEncode(color_linear.rgb);
        if (pp.movie != 0u) {
            // AutoHDR for a movie frame: the SDR video pixels get RenoDX's BT.2446a inverse
            // tone mapping (SDR white -> video_nits) instead of the flat SDR expansion.
            color = vec4(Hdr10MovieFromStored(stored, pp.video_nits, pp.peak_nits), 1.0);
        } else {
            color = vec4(Hdr10FromLinear(SrgbDecode(stored), pp.game_nits, pp.peak_nits), 1.0);
        }
    } else {
        if (pp.srgb_input != 0u) color_linear.rgb = degamma(color_linear.rgb);
        color = vec4(gamma(color_linear.rgb), color_linear.a);
    }
}
