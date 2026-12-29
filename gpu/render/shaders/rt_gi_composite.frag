// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3D (v1.3.9-beta): Full-Res Joint-Bilateral Upsample & Pure Additive Diffuse RT-GI
// Composite onto Pre-VFX HDR (ZERO post-lighting AO darkening -> strictly 0 double AO!).
//
// Blend equation (`srcColor = ONE`, `dstColor = ONE`, `colorWriteMask = R|G|B`, preserving `dst_a`):
//   dst_new.rgb = dst_old.rgb + gi_bounce
// Ambient Occlusion (Off / Default / XeGTAO / VBAO / Hardware RTAO) is strictly handled natively
// at `ps_c45c51cb` -> `R8Unorm [r13+0xc0]` BEFORE `ps_3fe9e964` IBL lighting.
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D tex_gi_final;  // Half-Res B10G11R11F denoised GI
layout(set = 0, binding = 1) uniform utexture2D tex_half_gbuf;// Half-Res R32Uint (z15 | oct12 | len5)
layout(set = 0, binding = 2) uniform texture2D tex_depth;     // Full-Res depth
layout(set = 0, binding = 3) uniform texture2D tex_normal;    // Full-Res world normal
layout(set = 0, binding = 4) uniform texture2D tex_g0;        // Full-Res spec F0 / lset
layout(set = 0, binding = 5) uniform texture2D tex_g2;        // Full-Res diffuse albedo
layout(set = 0, binding = 6) uniform sampler samp_point;
layout(set = 0, binding = 7) uniform sampler samp_linear;

layout(push_constant) uniform RtGiCompPush {
    float inv_half_w;
    float inv_half_h;
    float proj_z;
    float proj_w;
    float intensity;
    float ao_strength; // unused (reserved for ABI stability; 0 post-lighting AO!)
    uint flags;        // bit 2 = kRtGiCompFlagSplitRight (Left = Direct | Right = +RT-GI)
    float max_dist;
} pc;

float safe_linear_z(float d_raw) {
    const float denom = min(d_raw - pc.proj_z, -1e-8);
    return pc.proj_w / denom;
}

vec3 oct_decode(vec2 f) {
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) {
        const vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    const float l2 = dot(n, n);
    return (l2 > 1e-12) ? (n * inversesqrt(l2)) : vec3(0.0, 1.0, 0.0);
}

bool unpack_gbuf(uint packed, out float out_z, out vec3 out_n) {
    const uint z15 = packed & 0x7FFFu;
    if (z15 == 0u) {
        out_z = 0.0;
        out_n = vec3(0.0, 1.0, 0.0);
        return false;
    }
    const float t = float(z15 - 1u) * (1.0 / 32766.0);
    out_z = 0.05 * exp2(t * 13.3219280949);
    const vec2 oct = vec2(float((packed >> 15u) & 63u), float((packed >> 21u) & 63u)) * (2.0 / 63.0) - 1.0;
    out_n = oct_decode(oct);
    return (out_z > 0.01);
}

void main() {
    if ((pc.flags & 4u) != 0u && uv.x < 0.5) {
        discard;
    }

    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (d_c <= 0.0 || d_c >= 0.99995) {
        discard;
    }
    const float z_c = safe_linear_z(d_c);
    const float dist_fade = 1.0 - smoothstep(pc.max_dist * 0.72, pc.max_dist, z_c);
    if (dist_fade <= 0.001) {
        discard;
    }

    const vec3 nr = textureLod(sampler2D(tex_normal, samp_point), uv, 0.0).rgb * 2.0 - 1.0;
    const float nl2 = dot(nr, nr);
    const vec3 N_c = (nl2 > 1e-8) ? (nr * inversesqrt(nl2)) : vec3(0.0, 1.0, 0.0);

    // 4-tap Depth + OctNormal Joint-Bilateral Upsample from half-res RT-GI (0 OpImageFetch!).
    const vec2 inv_h = vec2(pc.inv_half_w, pc.inv_half_h);
    const vec2 half_sz = 1.0 / max(inv_h, vec2(1e-6));
    const vec2 hf = uv * half_sz - 0.5;
    const vec2 h0 = floor(hf);
    const vec2 f = clamp(hf - h0, vec2(0.0), vec2(1.0));
    const vec2 h_max = half_sz - vec2(1.0);

    const vec2 hpts[4] = vec2[4](
        clamp(h0 + vec2(0.0, 0.0), vec2(0.0), h_max),
        clamp(h0 + vec2(1.0, 0.0), vec2(0.0), h_max),
        clamp(h0 + vec2(0.0, 1.0), vec2(0.0), h_max),
        clamp(h0 + vec2(1.0, 1.0), vec2(0.0), h_max)
    );
    const float bw[4] = float[4](
        (1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y),
        (1.0 - f.x) * f.y,         f.x * f.y
    );

    vec3 acc = vec3(0.0);
    float w_sum = 0.0;
    float best_score = 1e9;
    vec3 best_val = vec3(0.0);

    for (int i = 0; i < 4; ++i) {
        const vec2 huv = (hpts[i] + 0.5) * inv_h;
        const vec3 val = max(textureLod(sampler2D(tex_gi_final, samp_point), huv, 0.0).rgb, vec3(0.0));
        const uint hg = textureLod(usampler2D(tex_half_gbuf, samp_point), huv, 0.0).r;
        float z_s;
        vec3 N_s;
        if (!unpack_gbuf(hg, z_s, N_s)) {
            continue;
        }
        const float rel_dz = abs(z_s - z_c) / max(z_c, 0.25);
        const float nd = max(dot(N_c, N_s), 0.0);
        const float nw = nd * nd * nd * nd;
        const float score = rel_dz + (1.0 - nw) * 0.25;
        if (score < best_score) {
            best_score = score;
            best_val = val;
        }
        const float w = bw[i] * exp(-rel_dz * rel_dz * 52.0) * max(nw, 0.02);
        acc += val * w;
        w_sum += w;
    }

    const vec3 gi_irr = max((w_sum > 1e-4) ? (acc / w_sum) : best_val, vec3(0.0));

    // Bloodborne PBR diffuse bounce reflectance (preserves true blacks while lifting dark Gothic
    // stone/wood/cloth cleanly into physical bounce readability).
    const vec3 g0_rgb = textureLod(sampler2D(tex_g0, samp_linear), uv, 0.0).rgb;
    const vec3 g2_rgb = textureLod(sampler2D(tex_g2, samp_linear), uv, 0.0).rgb;
    const vec3 F0 = g0_rgb * g0_rgb;
    const vec3 diff_albedo = max(g2_rgb * max(vec3(1.0) - F0, vec3(0.0)), vec3(0.0));
    const vec3 bounce_albedo = mix(diff_albedo, sqrt(diff_albedo) * 0.68, 0.45);

    vec3 gi_bounce = bounce_albedo * gi_irr * (pc.intensity * dist_fade);
    // Soft highlight knee prevents blazing bonfires / clockface from over-triggering Bloom.
    const float gb_l = dot(gi_bounce, vec3(0.2126, 0.7152, 0.0722));
    if (gb_l > 1.25) {
        const float knee = 1.25;
        const float capped = 1.25 + knee * (gb_l - 1.25) / (knee + (gb_l - 1.25));
        gi_bounce *= (capped / gb_l);
    }

    frag_color0 = vec4(max(gi_bounce, vec3(0.0)), 1.0);
}
