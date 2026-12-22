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
// The game's display gamma (sceVideoOutAdjustColor, 0.1..2.0; 1 = sRGB) changes the curve's exponent.
// gow3: the linear toe below the cutoff meets the curve at the cutoff for every gamma. It was
// d * rgb / gamma: at gamma 0.1 (Uncharted 2 photo mode Brightness 100) the darkest values rose ~3x
// above the curve, so a channel just under the cutoff came out brighter than one just over it and
// dark colours scrambled ("deep-fried"). At gamma 1 the slope is d, as before.
vec3 gamma(vec3 rgb) {
    const float e = 1.0 / (2.4 + 1.0 - pp.gamma);
    const float slope = pp.gamma == 1.0 ? d : (a * pow(cutoff, e) - b) / cutoff;
    return mix(
        a * pow(rgb, vec3(e)) - b,
        slope * rgb,
        lessThan(rgb, vec3(cutoff))
    );
}

// Exact inverse of gamma() at unit gamma, for buffers that are sRGB encoded but must be sampled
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
