// SPDX-License-Identifier: GPL-2.0-or-later
// Vulkan 1.3 SSGI v3: Full-Res Depth+Normal Joint Bilateral Upsample & Pure Additive Composite.
// Consumes the 2-pass depth+normal denoised Half-Res SSGI target and adds physically grounded
// diffuse indirect bounce onto hdr_image without double-darkening Bloodborne's GTAO crevices:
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
layout(set = 0, binding = 5) uniform texture2D normal_tex;
layout(set = 0, binding = 6) uniform sampler linear_samp;

layout(push_constant) uniform SsgiUpsamplePush {
    float inv_half_w;
    float inv_half_h;
    uint flags; // bit 0: has_normal_tex
    uint pad0;
} pc;

vec3 FetchWorldNormal(vec2 sample_uv) {
    const vec3 raw = textureLod(sampler2D(normal_tex, linear_samp), sample_uv, 0.0).rgb * 2.0 - 1.0;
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
    const vec3 N_c = has_norm ? FetchWorldNormal(uv) : vec3(0.0);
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
            const vec2 h_uv = (vec2(hpts[i]) + 0.5) * vec2(pc.inv_half_w, pc.inv_half_h);
            const vec3 N_s = FetchWorldNormal(h_uv);
            if (dot(N_s, N_s) > 0.5) {
                const float nd = max(dot(N_c, N_s), 0.0);
                nw = nd * nd * nd * nd;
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

    // Physically conserved multi-bounce diffuse reflectance calibrated for Bloodborne's dark Gothic
    // PBR materials (stone/wood/cloth linear albedo ~0.04..0.18) while keeping true blacks black.
    const vec3 g0_rgb = textureLod(sampler2D(g0_tex, linear_samp), uv, 0.0).rgb;
    const vec3 g2_rgb = textureLod(sampler2D(g2_tex, linear_samp), uv, 0.0).rgb;
    const vec3 F0 = g0_rgb * g0_rgb;
    const vec3 diff_albedo = max(g2_rgb * max(vec3(1.0) - F0, vec3(0.0)), vec3(0.0));
    const vec3 bounce_albedo = mix(diff_albedo, sqrt(diff_albedo) * 0.52, 0.38);

    vec3 gi_bounce = bounce_albedo * gi_irr;
    // Soft highlight ceiling protects Yebis/Native Bloom from over-triggering on super-bright fires.
    const float gb_l = dot(gi_bounce, vec3(0.2126, 0.7152, 0.0722));
    if (gb_l > 0.85) {
        const float knee = 0.90;
        const float capped = 0.85 + knee * (gb_l - 0.85) / (knee + (gb_l - 0.85));
        gi_bounce *= capped / gb_l;
    }

    // Pure additive indirect bounce (Bloodborne's GTAO already handles ambient occlusion cleanly).
    frag_color0 = vec4(max(gi_bounce, vec3(0.0)), 1.0);
}
