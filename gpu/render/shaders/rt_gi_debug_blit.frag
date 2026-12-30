// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Standardized X-Ray Debug Blit for Hardware RTAO & RT-GI.
//   - debug_mode == 3: RT-GI Irradiance Only (pure denoised 360-deg diffuse indirect light)
//   - debug_mode == 4: GI Hit Source Mask (Green=Screen HDR, Blue=Off-Screen 360, Yellow=Sky Miss)
//   - debug_mode == 5: Hardware RTAO Only (native Full-Res 1:1 3D world-space ambient occlusion!)
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 out_color;

layout(set = 0, binding = 0) uniform texture2D tex_gi_final;   // Half-Res B10G11R11F
layout(set = 0, binding = 1) uniform texture2D tex_depth;      // Full-Res depth
layout(set = 0, binding = 2) uniform sampler samp_point;
layout(set = 0, binding = 3) uniform sampler samp_linear;
layout(set = 0, binding = 4) uniform utexture2D tex_gi_src;    // Half-Res R8Uint hit source tag
layout(set = 0, binding = 5) uniform texture2D tex_rtao_final; // Full-Res R8Unorm denoised RTAO
layout(set = 0, binding = 6) uniform utexture2D tex_half_gbuf; // Reserved/half-res G-Buffer

layout(push_constant) uniform RtGiDebugPush {
    uint debug_mode; // 3 = GI Irradiance, 4 = GI Hit Source Mask, 5 = Hardware RTAO Only
    float intensity;
    float inv_half_w;
    float inv_half_h;
    float proj_z;
    float proj_w;
    uint pad0;
    uint pad1;
} pc;

void main() {
    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (d_c <= 0.0 || d_c >= 0.99995) {
        out_color = vec4(0.02, 0.025, 0.04, 1.0);
        return;
    }

    if (pc.debug_mode == 5u) {
        // Native Full-Res Hardware RTAO: direct 1:1 point read (zero upsampling, razor-sharp 1440p!).
        const float rtao = clamp(textureLod(sampler2D(tex_rtao_final, samp_point), uv, 0.0).r, 0.0, 1.0);
        out_color = vec4(vec3(rtao * 0.42), 1.0);
        return;
    }

    if (pc.debug_mode == 3u) {
        const vec3 gi = max(textureLod(sampler2D(tex_gi_final, samp_linear), uv, 0.0).rgb, vec3(0.0));
        out_color = vec4(gi * max(pc.intensity, 0.25), 1.0);
        return;
    }

    // Mode 4: GI Hit Source Mask (fill Medium checkerboard parity cleanly with 1-tap neighbor lookup).
    uint tag = textureLod(usampler2D(tex_gi_src, samp_point), uv, 0.0).r;
    if (tag == 0u) {
        const uint tr = textureLod(usampler2D(tex_gi_src, samp_point),
                                   uv + vec2(pc.inv_half_w, 0.0), 0.0).r;
        const uint td = textureLod(usampler2D(tex_gi_src, samp_point),
                                   uv + vec2(0.0, pc.inv_half_h), 0.0).r;
        const uint tu = textureLod(usampler2D(tex_gi_src, samp_point),
                                   uv - vec2(0.0, pc.inv_half_h), 0.0).r;
        tag = (tr != 0u) ? tr : ((td != 0u) ? td : tu);
    }

    vec3 col = vec3(0.06, 0.06, 0.08);
    if (tag == 1u) {
        col = vec3(0.10, 0.88, 0.34); // Green: Screen-Space HDR Reuse
    } else if (tag == 2u) {
        col = vec3(0.16, 0.46, 0.96); // Blue: Off-Screen 360-deg Analytical
    } else if (tag == 3u) {
        col = vec3(0.95, 0.80, 0.14); // Yellow: Live GPARAM Sky Miss
    }
    out_color = vec4(col * 0.42, 1.0);
}
