// SPDX-License-Identifier: GPL-2.0-or-later
// gow3 Frame Generation: merge a post-upscale 3D UI geometry depth pass that was drawn into its
// own separate depth target over the scene depth. ui_depth is the target's content after the UI
// draws, ui_bg the same target before them (its initial/cleared content) and scene_depth the
// scene depth copied at the upscale. Pixels the 3D UI pass wrote (depth differs from the
// background) use the UI depth; every other pixel keeps the scene depth.
#version 450

layout(binding = 0) uniform sampler2D ui_depth_tex;
layout(binding = 1) uniform sampler2D ui_bg_tex;
layout(binding = 2) uniform sampler2D scene_depth_tex;

layout(push_constant) uniform PushConstants {
    vec2 scale; // output-size source pixels per render-size destination pixel
} pc;

void main() {
    const ivec2 dst = ivec2(gl_FragCoord.xy);
    const ivec2 limit = textureSize(ui_depth_tex, 0) - ivec2(1);
    const ivec2 src = clamp(ivec2(vec2(dst) * pc.scale), ivec2(0), limit);
    const float ui_depth = texelFetch(ui_depth_tex, src, 0).r;
    const float ui_bg = texelFetch(ui_bg_tex, src, 0).r;
    const float scene_depth = texelFetch(scene_depth_tex, src, 0).r;
    gl_FragDepth = (ui_depth != ui_bg) ? ui_depth : scene_depth;
}
