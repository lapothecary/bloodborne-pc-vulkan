// SPDX-License-Identifier: GPL-2.0-or-later
// Fullscreen triangle vertex shader for lossless HDR passthrough before 3D bonfire heat haze quads.
#version 460

void main() {
    const vec2 pos[3] = vec2[3](
        vec2(-1.0, -1.0),
        vec2( 3.0, -1.0),
        vec2(-1.0,  3.0)
    );
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
}
