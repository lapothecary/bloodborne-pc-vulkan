// SPDX-License-Identifier: GPL-2.0-or-later
// Lossless bit-exact FP16 HDR scene copy before instanced 3D bonfire heat haze quads.
#version 460
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D hdr_tex;
layout(location = 0) out vec4 frag_color;

void main() {
    frag_color = texelFetch(hdr_tex, ivec2(gl_FragCoord.xy), 0);
}
