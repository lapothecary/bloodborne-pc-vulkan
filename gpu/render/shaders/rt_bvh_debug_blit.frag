// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Proxy-Res Safe Fullscreen Blit for RT BVH Debug View.
// Strictly 0 `OpImageFetch` — uses normalized `textureLod` for full DLSS/FSR/XeSS & HDR10 parity.
#version 460

layout(set = 0, binding = 0) uniform texture2D u_rt_debug_tex;
layout(set = 0, binding = 1) uniform sampler u_linear_samp;

layout(push_constant) uniform BlitPc {
    uint channel_mode; // 0 = RGBA passthrough, 1 = Moon RT Vis (.r), 2 = Local RT Vis (.a)
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

void main() {
    const vec4 s = textureLod(sampler2D(u_rt_debug_tex, u_linear_samp), v_uv, 0.0);
    if (pc.channel_mode == 1u) {
        const float v = clamp(s.r, 0.0, 1.0);
        out_color = vec4(vec3(v * 0.22), 1.0);
    } else if (pc.channel_mode == 2u) {
        const float v = clamp(s.a, 0.0, 1.0);
        out_color = vec4(vec3(v * 0.22), 1.0);
    } else {
        out_color = s;
    }
}
