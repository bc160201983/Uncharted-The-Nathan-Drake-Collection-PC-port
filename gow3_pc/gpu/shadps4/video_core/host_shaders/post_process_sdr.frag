// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// gow3: the SDR post-process (presentation) pass. Kept separate from post_process.frag so an
// SDR session runs the pre-HDR shader without the HDR10 branches or includes.
#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;

// Must match PostProcessingPass::Settings in pp_pass.h.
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
// The game's display gamma (sceVideoOutAdjustColor, 0.1..2.0; 1 = sRGB) changes the curve's
// exponent. For gamma <= 1 the linear toe meets the curve at the sRGB cutoff. For gamma > 1
// the offset curve would cross zero above that fixed cutoff, so use its tangent from the
// origin instead: output stays non-negative, continuous and increasing in the shadows.
vec3 gamma(vec3 rgb) {
    const float e = 1.0 / (2.4 + 1.0 - pp.gamma);
    if (pp.gamma > 1.0) {
        const float xt = pow(b / (a * (1.0 - e)), 1.0 / e);
        const float slope = a * e * pow(xt, e - 1.0);
        return mix(a * pow(rgb, vec3(e)) - b, slope * rgb, lessThan(rgb, vec3(xt)));
    }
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
    if (pp.srgb_input != 0u) color_linear.rgb = degamma(color_linear.rgb);
    color = vec4(gamma(color_linear.rgb), color_linear.a);
}
