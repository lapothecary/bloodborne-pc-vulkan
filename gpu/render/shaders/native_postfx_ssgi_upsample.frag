// SPDX-License-Identifier: GPL-2.0-or-later
// Vulkan 1.3 SSGI v3.5: Full-Res Depth+OctNormal 4-Tap Joint Bilateral Upsample & Pure Additive Composite.
// Reads full-res normal_tex ONCE for the center pixel and fetches all 4 half-res neighbors from
// the L2-resident RG16F octahedron normal target (5 -> 1 full-res normal fetches per pixel).
// dst_rgb = dst_rgb + frag_color0.rgb (colorWriteMask = R|G|B).
#version 460
#extension GL_EXT_samplerless_texture_functions : require

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D g0_tex;
layout(set = 0, binding = 1) uniform texture2D depth_tex;
layout(set = 0, binding = 2) uniform texture2D g2_tex;
layout(set = 0, binding = 3) uniform texture2D ssgi_denoised_tex;
layout(set = 0, binding = 4) uniform texture2D rad_mip0_tex;
layout(set = 0, binding = 5) uniform texture2D normal_tex;    // Full-Res G-Buffer normal (1 fetch)
layout(set = 0, binding = 6) uniform sampler linear_samp;
layout(set = 0, binding = 7) uniform texture2D ssgi_norm_tex; // Half-Res RG16F oct normal (4 fetches)

layout(push_constant) uniform SsgiUpsamplePush {
    float inv_half_w;
    float inv_half_h;
    uint flags; // bit 0: has_normal_tex
    float intensity;
} pc;

vec2 OctSignNotZero(vec2 v) {
    return vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
}

vec3 OctDecode(vec2 e) {
    if (abs(e.x) > 1.5 || abs(e.y) > 1.5) {
        return vec3(0.0);
    }
    vec3 v = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) {
        v.xy = (1.0 - abs(v.yx)) * OctSignNotZero(v.xy);
    }
    const float len2 = dot(v, v);
    return (len2 > 1e-6) ? (v * inversesqrt(len2)) : vec3(0.0);
}

vec3 FetchFullWorldNormal(vec2 sample_uv) {
    const ivec2 n_sz = max(textureSize(normal_tex, 0), ivec2(1));
    const ivec2 np = clamp(ivec2(sample_uv * vec2(n_sz)), ivec2(0), n_sz - ivec2(1));
    const vec3 raw = texelFetch(normal_tex, np, 0).rgb * 2.0 - 1.0;
    const float len2 = dot(raw, raw);
    return (len2 > 1e-6) ? (raw * inversesqrt(len2)) : vec3(0.0);
}

void main() {
    const ivec2 depth_sz = max(textureSize(depth_tex, 0), ivec2(1));
    const ivec2 depth_max = depth_sz - ivec2(1);
    const float d_c = texelFetch(depth_tex, clamp(ivec2(uv * vec2(depth_sz)), ivec2(0), depth_max), 0).r;
    if (d_c >= 0.99995 || d_c <= 0.0) {
        discard;
    }

    const ivec2 half_sz = max(textureSize(ssgi_denoised_tex, 0), ivec2(1));
    const ivec2 half_max = half_sz - ivec2(1);
    const vec2 hf = uv * vec2(half_sz) - 0.5;
    const ivec2 h0 = ivec2(floor(hf));
    const vec2 f = clamp(hf - vec2(h0), vec2(0.0), vec2(1.0));

    const ivec2 hpts[4] = ivec2[4](
        clamp(h0 + ivec2(0, 0), ivec2(0), half_max),
        clamp(h0 + ivec2(1, 0), ivec2(0), half_max),
        clamp(h0 + ivec2(0, 1), ivec2(0), half_max),
        clamp(h0 + ivec2(1, 1), ivec2(0), half_max)
    );
    const float bw[4] = float[4](
        (1.0 - f.x) * (1.0 - f.y),
        f.x * (1.0 - f.y),
        (1.0 - f.x) * f.y,
        f.x * f.y
    );

    const float inv_d_c = max(1.0 - d_c, 1e-5);
    const float rcp_inv_d_c = 1.0 / inv_d_c;

    const bool has_norm = (pc.flags & 1u) != 0u;
    const vec3 N_c = has_norm ? FetchFullWorldNormal(uv) : vec3(0.0);
    const bool valid_norm = has_norm && (dot(N_c, N_c) > 0.5);

    vec3 acc = vec3(0.0);
    float w_sum = 0.0;
    float best_score = 1e9;
    vec3 best_val = vec3(0.0);
    for (int i = 0; i < 4; ++i) {
        const float inv_d_s = texelFetch(rad_mip0_tex, hpts[i], 0).a;
        const vec3 val = texelFetch(ssgi_denoised_tex, hpts[i], 0).rgb;
        const float dz_rel = abs(inv_d_s - inv_d_c) * rcp_inv_d_c;
        float nw = 1.0;
        if (valid_norm) {
            const vec3 N_s = OctDecode(texelFetch(ssgi_norm_tex, hpts[i], 0).rg);
            if (dot(N_s, N_s) > 0.5) {
                const float nd = max(dot(N_c, N_s), 0.0);
                const float nd2 = nd * nd;
                nw = nd2 * nd2;
            }
        }
        const float score = dz_rel + (1.0 - nw) * 0.25;
        if (score < best_score) {
            best_score = score;
            best_val = val;
        }
        const float w = bw[i] * exp(-dz_rel * dz_rel * 44.0) * max(nw, 0.02);
        acc += val * w;
        w_sum += w;
    }
    const vec3 gi_irr = (w_sum > 1e-4) ? (acc / w_sum) : best_val;

    // Physically grounded diffuse bounce reflectance calibrated for Bloodborne's dark Gothic
    // PBR materials (linear albedo ~0.04..0.18) while keeping true blacks at 0.0.
    const vec3 g0_rgb = textureLod(sampler2D(g0_tex, linear_samp), uv, 0.0).rgb;
    const vec3 g2_rgb = textureLod(sampler2D(g2_tex, linear_samp), uv, 0.0).rgb;
    const vec3 F0 = g0_rgb * g0_rgb;
    const vec3 diff_albedo = max(g2_rgb * max(vec3(1.0) - F0, vec3(0.0)), vec3(0.0));
    const vec3 bounce_albedo = mix(diff_albedo, sqrt(diff_albedo) * 0.65, 0.50);

    vec3 gi_bounce = bounce_albedo * gi_irr * pc.intensity;
    // Soft highlight ceiling protects Yebis/Native Bloom from over-triggering on blazing fires.
    const float gb_l = dot(gi_bounce, vec3(0.2126, 0.7152, 0.0722));
    if (gb_l > 1.15) {
        const float knee = 1.15;
        const float capped = 1.15 + knee * (gb_l - 1.15) / (knee + (gb_l - 1.15));
        gi_bounce *= capped / gb_l;
    }

    // Pure additive indirect bounce (Bloodborne's GTAO already handles ambient occlusion cleanly).
    frag_color0 = vec4(max(gi_bounce, vec3(0.0)), 1.0);
}
