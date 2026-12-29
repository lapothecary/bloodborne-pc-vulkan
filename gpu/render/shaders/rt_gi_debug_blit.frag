// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Developer Debug Visualization Blit for Hardware RTAO + RT-GI.
//   - debug_mode == 2: RT-GI Irradiance Only (pure denoised 360-deg diffuse indirect light)
//   - debug_mode == 3: Hardware RTAO Only (world-space 3D ambient occlusion, 0 screen-edge fade)
//   - debug_mode == 4: Split Screen (Left half = Hardware RTAO, Right half = RT-GI Irradiance)
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform texture2D tex_gi_final; // Half-Res RGBA16F (rgb=GI, a=RTAO)
layout(set = 0, binding = 1) uniform texture2D tex_depth;    // Full-Res depth
layout(set = 0, binding = 2) uniform sampler samp_point;
layout(set = 0, binding = 3) uniform sampler samp_linear;

layout(push_constant) uniform RtGiDebugPush {
    uint debug_mode; // 2 = GI Irradiance, 3 = RTAO Only, 4 = Split (Left RTAO | Right GI)
    float intensity;
    float pad0;
    float pad1;
} pc;

void main() {
    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (d_c <= 0.0 || d_c >= 0.99995) {
        out_color = vec4(0.02, 0.025, 0.04, 1.0);
        return;
    }

    const vec4 gi_ao = max(textureLod(sampler2D(tex_gi_final, samp_linear), uv, 0.0), vec4(0.0));
    const vec3 gi_vis = gi_ao.rgb * max(pc.intensity, 0.25);
    // Modest linear scale (`0.42`) keeps RTAO white crevices crisp without blowing out auto-exposure.
    const vec3 ao_vis = vec3(clamp(gi_ao.a, 0.0, 1.0) * 0.42);

    if (pc.debug_mode == 2u) {
        out_color = vec4(gi_vis, 1.0);
    } else if (pc.debug_mode == 3u) {
        out_color = vec4(ao_vis, 1.0);
    } else {
        // Mode 4: crisp 1-pixel divider at x = 0.5 (Left: RTAO | Right: RT-GI Irradiance).
        if (abs(uv.x - 0.5) < 0.0008) {
            out_color = vec4(0.6, 0.48, 0.12, 1.0);
        } else {
            out_color = vec4((uv.x < 0.5) ? ao_vis : gi_vis, 1.0);
        }
    }
}
