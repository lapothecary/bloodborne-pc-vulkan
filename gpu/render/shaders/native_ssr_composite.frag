// SPDX-License-Identifier: GPL-2.0-or-later
// Native Vulkan 1.3 Joint-Bilateral SSR Filter & Energy-Conserving PBR Composite (Optimized Pass 2).
// Blends directly onto the current-frame pre-VFX HDR target right after GXLightComposite
// (additive signed FP16 blend: dst_rgb = dst_rgb + frag_color0.rgb, preserving dst_a untouched).
// Early-discards dry matte pixels (<0.30) and zero-confidence tiles BEFORE any normal/depth taps.
#version 460
#extension GL_EXT_samplerless_texture_functions : require

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D ssr_trace_tex;
layout(set = 0, binding = 1) uniform texture2D full_depth_tex;
layout(set = 0, binding = 2) uniform texture2D gloss_tex;
layout(set = 0, binding = 3) uniform texture2D normal_tex;
layout(set = 0, binding = 4) uniform texture2D spec_tex;
layout(set = 0, binding = 5) uniform texture2D ao_tex;
layout(set = 0, binding = 6) uniform texture2D env_tex;
layout(set = 0, binding = 7) uniform texture2D rad_mip0_tex;
layout(set = 0, binding = 8) uniform sampler linear_samp;
layout(set = 0, binding = 9, std430) readonly buffer Ssbo1Buf {
    uint data[];
} ssbo_1;
layout(set = 0, binding = 10, std430) readonly buffer Ssbo2Buf {
    uint data[];
} ssbo_2;

layout(push_constant) uniform SsrCompPush {
    uint d0_offset;
    uint d1_offset;
    uint flags; // bit 0 = ultra_mode (full-res trace), bit 1 = spec_ao_on (Enhanced GTAO)
    uint pad0;
} pc;

float s1f(uint idx) { return uintBitsToFloat(ssbo_1.data[idx]); }
float s2f(uint idx) { return uintBitsToFloat(ssbo_2.data[idx]); }
vec4 load_s1_v4(uint idx) { return vec4(s1f(idx), s1f(idx + 1u), s1f(idx + 2u), s1f(idx + 3u)); }

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

void main() {
    const float gloss_x = textureLod(sampler2D(gloss_tex, linear_samp), uv, 0.0).x;
    if (gloss_x < 0.30) {
        discard;
    }

    const ivec2 depth_sz = max(textureSize(full_depth_tex, 0), ivec2(1));
    const ivec2 depth_max = depth_sz - ivec2(1);
    const ivec2 fp = clamp(ivec2(uv * vec2(depth_sz)), ivec2(0), depth_max);
    const float d_c = texelFetch(full_depth_tex, fp, 0).r;
    if (d_c >= 0.99995 || d_c <= 0.0) {
        discard;
    }

    const ivec2 ssr_sz = max(textureSize(ssr_trace_tex, 0), ivec2(1));
    const ivec2 ssr_max = ssr_sz - ivec2(1);
    const bool ultra_full_res = (pc.flags & 1u) != 0u;

    const float inv_d_c = max(1.0 - d_c, 1e-5);
    const float rcp_inv_d_c = 1.0 / inv_d_c;

    vec3 N_c = vec3(0.0, 1.0, 0.0);
    bool have_n_c = false;
    vec4 ssr = vec4(0.0);

    if (ultra_full_res) {
        const ivec2 sp = clamp(ivec2(uv * vec2(ssr_sz)), ivec2(0), ssr_max);
        const vec4 center = texelFetch(ssr_trace_tex, sp, 0);
        if (gloss_x >= 0.78) {
            // Razor-sharp wet puddles / blood / polished marble: exact 1:1 full-res sample.
            if (center.a <= 0.002) {
                discard;
            }
            ssr = center;
        } else {
            // Fetch 4 cardinal SSR neighbors FIRST; if all 5 have zero confidence, discard
            // immediately without fetching any depth or normal neighbors!
            const ivec2 n0 = clamp(sp + ivec2(-1, 0), ivec2(0), ssr_max);
            const ivec2 n1 = clamp(sp + ivec2( 1, 0), ivec2(0), ssr_max);
            const ivec2 n2 = clamp(sp + ivec2( 0,-1), ivec2(0), ssr_max);
            const ivec2 n3 = clamp(sp + ivec2( 0, 1), ivec2(0), ssr_max);
            const vec4 v0 = texelFetch(ssr_trace_tex, n0, 0);
            const vec4 v1 = texelFetch(ssr_trace_tex, n1, 0);
            const vec4 v2 = texelFetch(ssr_trace_tex, n2, 0);
            const vec4 v3 = texelFetch(ssr_trace_tex, n3, 0);
            if (max(center.a, max(max(v0.a, v1.a), max(v2.a, v3.a))) <= 0.002) {
                discard;
            }
            const vec3 n_raw = textureLod(sampler2D(normal_tex, linear_samp), uv, 0.0).rgb * 2.0 - 1.0;
            N_c = n_raw * safe_rsq(dot(n_raw, n_raw));
            have_n_c = true;

            const ivec2 npts[4] = ivec2[4](n0, n1, n2, n3);
            const vec4 nvals[4] = vec4[4](v0, v1, v2, v3);
            vec4 acc = center * 2.0;
            float w_sum = 2.0;
            for (int i = 0; i < 4; ++i) {
                const vec2 nuv = (vec2(npts[i]) + 0.5) / vec2(ssr_sz);
                const ivec2 nfp = clamp(ivec2(nuv * vec2(depth_sz)), ivec2(0), depth_max);
                const float d_s = texelFetch(full_depth_tex, nfp, 0).r;
                const float dz = abs((1.0 - d_s) - inv_d_c) * rcp_inv_d_c;
                if (dz > 0.25) {
                    continue;
                }
                const vec3 nr = textureLod(sampler2D(normal_tex, linear_samp), nuv, 0.0).rgb * 2.0 - 1.0;
                const vec3 N_s = nr * safe_rsq(dot(nr, nr));
                const float nd = max(dot(N_c, N_s), 0.0);
                const float w = exp(-dz * dz * 64.0) * (nd * nd * nd * nd);
                acc += nvals[i] * w;
                w_sum += w;
            }
            ssr = acc / max(w_sum, 1e-4);
        }
    } else {
        // Standard Half-Res: fetch 4 half-res SSR taps FIRST and discard zero-hit tiles
        // before doing any depth/normal bilateral fetches!
        const vec2 hf = uv * vec2(ssr_sz) - 0.5;
        const ivec2 h0 = ivec2(floor(hf));
        const vec2 f = clamp(hf - vec2(h0), vec2(0.0), vec2(1.0));
        const ivec2 hpts[4] = ivec2[4](
            clamp(h0 + ivec2(0, 0), ivec2(0), ssr_max),
            clamp(h0 + ivec2(1, 0), ivec2(0), ssr_max),
            clamp(h0 + ivec2(0, 1), ivec2(0), ssr_max),
            clamp(h0 + ivec2(1, 1), ivec2(0), ssr_max)
        );
        const vec4 vals[4] = vec4[4](
            texelFetch(ssr_trace_tex, hpts[0], 0),
            texelFetch(ssr_trace_tex, hpts[1], 0),
            texelFetch(ssr_trace_tex, hpts[2], 0),
            texelFetch(ssr_trace_tex, hpts[3], 0)
        );
        if (max(max(vals[0].a, vals[1].a), max(vals[2].a, vals[3].a)) <= 0.002) {
            discard;
        }
        const vec3 n_raw = textureLod(sampler2D(normal_tex, linear_samp), uv, 0.0).rgb * 2.0 - 1.0;
        N_c = n_raw * safe_rsq(dot(n_raw, n_raw));
        have_n_c = true;

        const float bw[4] = float[4](
            (1.0 - f.x) * (1.0 - f.y),
            f.x * (1.0 - f.y),
            (1.0 - f.x) * f.y,
            f.x * f.y
        );
        vec4 acc = vec4(0.0);
        float w_sum = 0.0;
        float best_dz = 1e9;
        vec4 best_val = vec4(0.0);
        for (int i = 0; i < 4; ++i) {
            const vec2 nuv = (vec2(hpts[i]) + 0.5) / vec2(ssr_sz);
            const ivec2 nfp = clamp(ivec2(nuv * vec2(depth_sz)), ivec2(0), depth_max);
            const float d_s = texelFetch(full_depth_tex, nfp, 0).r;
            const float dz = abs((1.0 - d_s) - inv_d_c) * rcp_inv_d_c;
            if (dz < best_dz) {
                best_dz = dz;
                best_val = vals[i];
            }
            if (dz > 0.30) {
                continue;
            }
            const vec3 nr = textureLod(sampler2D(normal_tex, linear_samp), nuv, 0.0).rgb * 2.0 - 1.0;
            const vec3 N_s = nr * safe_rsq(dot(nr, nr));
            const float nd = max(dot(N_c, N_s), 0.0);
            const float w = bw[i] * exp(-dz * dz * 56.0) * (nd * nd * nd * nd);
            acc += vals[i] * w;
            w_sum += w;
        }
        ssr = (w_sum > 1e-4) ? (acc / w_sum) : best_val;
    }

    if (ssr.a <= 0.002) {
        discard;
    }

    if (!have_n_c) {
        const vec3 n_raw = textureLod(sampler2D(normal_tex, linear_samp), uv, 0.0).rgb * 2.0 - 1.0;
        N_c = n_raw * safe_rsq(dot(n_raw, n_raw));
    }

    // Exact Bloodborne PBR Fresnel + AO + Specular Micro-Occlusion (matching ps_3fe9e964.frag).
    const uint d0 = pc.d0_offset;
    const uint d1 = pc.d1_offset;
    const vec4 tex_ao  = textureLod(sampler2D(ao_tex, linear_samp), uv, 0.0);
    const vec4 tex_env = textureLod(sampler2D(env_tex, linear_samp), uv, 0.0);
    const vec3 tex_spec = textureLod(sampler2D(spec_tex, linear_samp), uv, 0.0).rgb;

    const vec3 ao_w = vec3(s2f(d1 + 76u), s2f(d1 + 77u), s2f(d1 + 78u));
    const float raw_ao_prod = tex_ao.x * tex_ao.y;
    const vec3 ao_factor = raw_ao_prod * fma(vec3(tex_env.w), -1.0 + (tex_ao.w * ao_w + (1.0 - ao_w)), vec3(1.0));

    const vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const vec4 clip_p = vec4(ndc, d_c, 1.0);
    const float inv_w = 1.0 / dot(load_s1_v4(d0 + 12u), clip_p);
    const vec3 pos_v = vec3(
        dot(load_s1_v4(d0 + 0u), clip_p),
        dot(load_s1_v4(d0 + 4u), clip_p),
        dot(load_s1_v4(d0 + 8u), clip_p)
    ) * inv_w;
    const vec3 V = -pos_v * safe_rsq(dot(pos_v, pos_v));
    const vec3 V_world = vec3(
        dot(vec3(s1f(d0 + 32u), s1f(d0 + 33u), s1f(d0 + 34u)), V),
        dot(vec3(s1f(d0 + 36u), s1f(d0 + 37u), s1f(d0 + 38u)), V),
        dot(vec3(s1f(d0 + 40u), s1f(d0 + 41u), s1f(d0 + 42u)), V)
    );
    const float NdotV = clamp(dot(V_world, N_c), 0.0, 1.0);

    vec3 spec_ao_factor = ao_factor;
    const bool spec_ao_on = ((pc.flags & 2u) != 0u) && (raw_ao_prod > 0.0);
    if (spec_ao_on) {
        const float raw_ao = clamp(raw_ao_prod, 0.0, 1.0);
        const float spec_ao = clamp(exp2(log2(max(NdotV + raw_ao, 1e-6)) * exp2(fma(16.0, gloss_x, -17.0))) - 1.0 + raw_ao, 0.0, 1.0);
        spec_ao_factor *= mix(1.0, spec_ao / max(raw_ao, 1e-4), 0.85);
    }

    const float om_nv = 1.0 - NdotV;
    const float om_nv2 = om_nv * om_nv;
    const float fresnel = om_nv2 * om_nv2 * om_nv;
    const vec3 spec_sq = tex_spec * tex_spec;
    const float gloss_sq = gloss_x * gloss_x;
    const vec3 spec_fresnel = spec_sq + ((-spec_sq * fresnel + fresnel) * gloss_sq);

    const vec3 cur_est = max(textureLod(sampler2D(rad_mip0_tex, linear_samp), uv, 0.0).rgb, vec3(0.0));
    const vec3 env_contrib = max(spec_ao_factor * tex_env.rgb, vec3(0.0));
    const vec3 ssr_contrib = max(spec_ao_factor * spec_fresnel * max(ssr.rgb, vec3(0.0)), vec3(0.0));
    const vec3 delta = clamp(ssr.a, 0.0, 1.0) * (ssr_contrib - min(env_contrib, cur_est));

    frag_color0 = vec4(delta, 0.0);
}
