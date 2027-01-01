// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2C (v1.3.9-beta): Full-Res Joint-Bilateral Upsample & Pure Additive PBR Direct
// Illumination Composite (plus Opaque Irradiance-Only X-Ray Debug mode).
//
// Multiplies denoised half-res demodulated Diffuse Irradiance by full-res `diff_albedo` and
// Specular Irradiance by full-res `F0` so 100% of Bloodborne's 1440p surface detail stays sharp.
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D tex_diff_final;
layout(set = 0, binding = 1) uniform texture2D tex_spec_final;
layout(set = 0, binding = 2) uniform utexture2D tex_half_gbuf;
layout(set = 0, binding = 3) uniform texture2D tex_depth;
layout(set = 0, binding = 4) uniform texture2D tex_normal;
layout(set = 0, binding = 5) uniform texture2D tex_g0;
layout(set = 0, binding = 6) uniform texture2D tex_g2;
layout(set = 0, binding = 7) uniform sampler samp_point;
layout(set = 0, binding = 8) uniform sampler samp_linear;

layout(push_constant) uniform CompPush {
    float inv_half_w;
    float inv_half_h;
    float proj_z;
    float proj_w;
    float intensity;
    float max_dist;
    uint flags; // bit 0 = SplitRight, bit 1 = DebugIrradianceOnly
    float hdr_knee;
} pc;

const uint kCompFlagSplitRight    = 1u << 0u;
const uint kCompFlagDebugOnly     = 1u << 1u;
const uint kCompFlagDebugHasDepth = 1u << 2u;

float safe_linear_z(float d_raw) {
    const float denom = min(d_raw - pc.proj_z, -1e-8);
    return pc.proj_w / denom;
}

vec3 oct_decode(vec2 f) {
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    if (n.z < 0.0) {
        n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    }
    const float l2 = dot(n, n);
    return (l2 > 1e-12) ? (n * inversesqrt(l2)) : vec3(0.0, 1.0, 0.0);
}

bool unpack_gbuf(uint packed, out float out_z, out vec3 out_n) {
    const uint z16 = packed & 0xFFFFu;
    if (z16 == 0u) {
        out_z = 0.0;
        out_n = vec3(0.0, 1.0, 0.0);
        return false;
    }
    const float t = float(z16 - 1u) * (1.0 / 65534.0);
    out_z = 0.05 * exp2(t * 13.3219280949);
    const vec2 oct = vec2(float((packed >> 16u) & 255u), float((packed >> 24u) & 255u)) *
                         (2.0 / 255.0) -
                     1.0;
    out_n = oct_decode(oct);
    return (out_z > 0.01);
}

void main() {
    const bool debug_only = (pc.flags & kCompFlagDebugOnly) != 0u;
    const bool debug_has_depth = (pc.flags & kCompFlagDebugHasDepth) != 0u;

    if (debug_only && !debug_has_depth) {
        // Fallback X-Ray blit when no full-res scene depth view is available.
        const uint hg_c = textureLod(usampler2D(tex_half_gbuf, samp_point), uv, 0.0).r;
        float z_h;
        vec3 n_h;
        if (!unpack_gbuf(hg_c, z_h, n_h)) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        const float dist_fade_d = 1.0 - smoothstep(pc.max_dist * 0.78, pc.max_dist, z_h);
        const vec3 dd = max(textureLod(sampler2D(tex_diff_final, samp_linear), uv, 0.0).rgb, vec3(0.0));
        const vec3 ds = max(textureLod(sampler2D(tex_spec_final, samp_linear), uv, 0.0).rgb, vec3(0.0));
        frag_color0 = vec4((dd + ds * 0.5) * (pc.intensity * dist_fade_d), 1.0);
        return;
    }

    if (!debug_only && (pc.flags & kCompFlagSplitRight) != 0u && uv.x < 0.5) {
        discard;
    }

    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (!(d_c > 0.0 && d_c < 0.99995)) {
        if (debug_only) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        discard;
    }
    const float z_c = safe_linear_z(d_c);
    const float dist_fade = 1.0 - smoothstep(pc.max_dist * 0.78, pc.max_dist, z_c);
    if (dist_fade <= 0.001) {
        if (debug_only) {
            frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        discard;
    }

    vec3 N_c = vec3(0.0, 1.0, 0.0);
    if (!debug_only) {
        const vec3 nr = textureLod(sampler2D(tex_normal, samp_point), uv, 0.0).rgb * 2.0 - 1.0;
        const float nl2 = dot(nr, nr);
        N_c = (nl2 > 1e-8) ? (nr * inversesqrt(nl2)) : vec3(0.0, 1.0, 0.0);
    }

    // Full-Res 4-tap Depth (+ OctNormal in Final) Joint-Bilateral Upsample (0 OpImageFetch).
    // Keeps thin wrought-iron silhouettes, urn rims, and character outlines razor-sharp at 1440p
    // in BOTH Final gameplay composite AND Irradiance-Only X-Ray debug view!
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

    vec3 acc_d = vec3(0.0);
    vec3 acc_s = vec3(0.0);
    float w_sum = 0.0;
    float best_score = 1e9;
    vec3 best_d = vec3(0.0);
    vec3 best_s = vec3(0.0);

    for (int i = 0; i < 4; ++i) {
        const vec2 huv = (hpts[i] + 0.5) * inv_h;
        const vec3 vd = max(textureLod(sampler2D(tex_diff_final, samp_point), huv, 0.0).rgb, vec3(0.0));
        const vec3 vs = max(textureLod(sampler2D(tex_spec_final, samp_point), huv, 0.0).rgb, vec3(0.0));
        const uint hg = textureLod(usampler2D(tex_half_gbuf, samp_point), huv, 0.0).r;
        float z_s;
        vec3 N_s;
        if (!unpack_gbuf(hg, z_s, N_s)) {
            continue;
        }
        const float rel_dz = abs(z_s - z_c) / max(z_c, 0.25);
        float nw = 1.0;
        if (!debug_only) {
            const float nd = max(dot(N_c, N_s), 0.0);
            nw = max(nd * nd, 0.08);
        }
        const float score = rel_dz + (1.0 - nw) * 0.20;
        if (score < best_score) {
            best_score = score;
            best_d = vd;
            best_s = vs;
        }
        const float w_z = exp(-rel_dz * rel_dz * (debug_only ? 110.0 : 72.0));
        const float w = bw[i] * w_z * nw;
        acc_d += vd * w;
        acc_s += vs * w;
        w_sum += w;
    }

    const vec3 diff_irr = max((w_sum > 1e-4) ? (acc_d / w_sum) : best_d, vec3(0.0));
    const vec3 spec_irr = max((w_sum > 1e-4) ? (acc_s / w_sum) : best_s, vec3(0.0));

    if (debug_only) {
        const vec3 dbg = (diff_irr + spec_irr * 0.5) * (pc.intensity * dist_fade);
        frag_color0 = vec4(dbg, 1.0);
        return;
    }

    const vec3 g0_rgb = textureLod(sampler2D(tex_g0, samp_linear), uv, 0.0).rgb;
    const vec3 g2_rgb = textureLod(sampler2D(tex_g2, samp_linear), uv, 0.0).rgb;
    const vec3 F0 = g0_rgb * g0_rgb;
    const vec3 diff_albedo = max(g2_rgb * max(vec3(1.0) - F0, vec3(0.0)), vec3(0.0));

    vec3 contrib = (diff_albedo * diff_irr + F0 * spec_irr) * (pc.intensity * dist_fade);

    // Gentle HDR highlight roll-off prevents extreme nearby fire/candle cores from over-triggering Bloom.
    const float lum = dot(contrib, vec3(0.2126, 0.7152, 0.0722));
    if (lum > pc.hdr_knee && pc.hdr_knee > 0.1) {
        const float k = pc.hdr_knee;
        const float capped = k + k * (lum - k) / (k + (lum - k));
        contrib *= (capped / lum);
    }

    frag_color0 = vec4(max(contrib, vec3(0.0)), 1.0);
}
