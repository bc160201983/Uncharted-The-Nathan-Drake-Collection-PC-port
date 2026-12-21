// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: AMD FSR 3 Frame Generation output conversion.
// The generated frame is RGBA8 (SDR, SRGB transfer) or RGBA16F (HDR10, PQ transfer) at the
// display size; write it into the swapchain-format frame image (RGBA8/BGRA8 or A2B10G10R10)
// for the presenter's blit and overlay.

#version 450
#extension GL_EXT_samplerless_texture_functions : require

layout(location = 0) out vec4 color;
layout(binding = 0) uniform texture2D source_color;

void main() {
    color = texelFetch(source_color, ivec2(gl_FragCoord.xy), 0);
    color.a = 1.0;
}
