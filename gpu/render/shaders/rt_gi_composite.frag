// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3C + 3D (v1.3.9-beta): Full-Res Joint-Bilateral Upsample & Art-Direction-Preserving
// Hardware RTAO + RT-GI Composite onto Pre-VFX HDR.
//
// Blend equation (`srcColor = ONE`, `dstColor = SRC_ALPHA`, `colorWriteMask = R|G|B`, preserving `dst_a`):
//   dst_new.rgb = dst_old.rgb * frag_color0.a + frag_color0.rgb
//     - `frag_color0.a` (`ao_mul` in [0.42 .. 1.0]): luminance-protected world-space RTAO crevice
//       darkening (grounds dark corners/alcoves/under-floorboards while leaving direct fires &
//       moonlight highlights untouched + preserving 25-40% Hero Readability Fill on the Hunter!).
//     - `frag_color0.rgb` (`gi_bounce`): physically grounded 360-deg diffuse bounce modulated by
//       Bloodborne's G-Buffer diffuse albedo (`g2.rgb * (1 - g0.rgb^2)`) & tunable `pc.intensity`.
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D tex_gi_final;  // Half-Res RGBA16F (rgb=GI, a=RTAO)
layout(set = 0, binding = 1) uniform utexture2D tex_half_gbuf;// Half-Res R32Uint (z15 | oct12 | len5)
layout(set = 0, binding = 2) uniform texture2D tex_depth;     // Full-Res depth
layout(set = 0, binding = 3) uniform texture2D tex_normal;    // Full-Res world normal
layout(set = 0, binding = 4) uniform texture2D tex_g0;        // Full-Res spec F0 / lset
layout(set = 0, binding = 5) uniform texture2D tex_g2;        // Full-Res diffuse albedo
layout(set = 0, binding = 6) uniform texture2D tex_rad_mip0;  // Half-Res pre-GI HDR luma reference
layout(set = 0, binding = 7) uniform sampler samp_point;
layout(set = 0, binding = 8) uniform sampler samp_linear;

layout(push_constant) uniform RtGiCompPush {
    float inv_half_w;
    float inv_half_h;
    float proj_z;
    float proj_w;
    float intensity;
    float ao_strength;
    uint flags; // bit 0 = ao_darken, bit 1 = hero_readability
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

    // 4-tap Depth + OctNormal Joint-Bilateral Upsample from half-res RT-GI + RTAO (0 OpImageFetch!).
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

    vec4 acc = vec4(0.0);
    float w_sum = 0.0;
    float best_score = 1e9;
    vec4 best_val = vec4(0.0, 0.0, 0.0, 1.0);

    for (int i = 0; i < 4; ++i) {
        const vec2 huv = (hpts[i] + 0.5) * inv_h;
        const vec4 val = max(textureLod(sampler2D(tex_gi_final, samp_point), huv, 0.0), vec4(0.0));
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

    const vec4 gi_ao = (w_sum > 1e-4) ? (acc / w_sum) : best_val;
    const vec3 gi_irr = max(gi_ao.rgb, vec3(0.0));
    const float rtao = clamp(gi_ao.a, 0.0, 1.0);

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

    // Luminance-protected world-space RTAO crevice darkening:
    // Attenuates Bloodborne's flat baked ambient in occluded corners/crevices without dulling
    // direct bright lights or crushing the Hunter's black coat into a featureless cutout!
    float ao_mul = 1.0;
    if ((pc.flags & 1u) != 0u) {
        const vec3 cur_hdr = max(textureLod(sampler2D(tex_rad_mip0, samp_linear), uv, 0.0).rgb, vec3(0.0));
        const float cur_l = dot(cur_hdr, vec3(0.2126, 0.7152, 0.0722));
        const float direct_protect = 1.0 / (1.0 + cur_l * 2.2);
        // Hero Readability Guard (Roadmap Sec 1): protect dark near-camera silhouettes (Hunter coat).
        float min_floor = 0.38;
        if ((pc.flags & 2u) != 0u) {
            const float near_hero = 1.0 - smoothstep(2.2, 6.0, z_c);
            min_floor = mix(0.38, 0.58, near_hero);
        }
        const float eff_str = pc.ao_strength * direct_protect * dist_fade;
        ao_mul = clamp(mix(1.0, max(rtao, min_floor), eff_str), min_floor, 1.0);
    }

    frag_color0 = vec4(max(gi_bounce, vec3(0.0)), ao_mul);
}
