// SPDX-License-Identifier: GPL-2.0-or-later
// Pack #6: Sparse Bilinear Additive Composite for Half-Resolution FP16 Light-Shafts.
// Discards zero-contribution pixels so dark lower-screen geometry skips 1440p FP16 ROP RMW.
#version 460
precision highp float;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D half_shaft_tex;
layout(set = 0, binding = 1) uniform sampler linear_clamp;

void main() {
    const vec4 c = textureLod(sampler2D(half_shaft_tex, linear_clamp), uv, 0.0);
    if (max(c.r, max(c.g, c.b)) <= 1e-6) {
        discard;
    }
    frag_color0 = vec4(c.rgb, 0.0);
}
