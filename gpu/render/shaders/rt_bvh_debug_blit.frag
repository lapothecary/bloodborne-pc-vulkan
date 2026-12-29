// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Proxy-Res Safe Fullscreen Blit for RT BVH Debug View.
// Strictly 0 `OpImageFetch` — uses normalized `textureLod` for full DLSS/FSR/XeSS & HDR10 parity.
#version 460

layout(set = 0, binding = 0) uniform texture2D u_rt_debug_tex;
layout(set = 0, binding = 1) uniform sampler u_linear_samp;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

void main() {
    out_color = textureLod(sampler2D(u_rt_debug_tex, u_linear_samp), v_uv, 0.0);
}
