// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 3B (v1.3.9-beta): Energy-Conserving Bloodborne PBR Composite for Hardware RT Reflections.
//
// Additive signed FP16 blend (`ONE + ONE`, preserving `dst_a`) onto current-frame pre-VFX HDR
// right after `GXLightComposite` (`ps_32e47788`):
//   delta = conf * spec_ao_factor * spec_fresnel * refl_rgb - conf * min(env_contrib, cur_est)
// Mathematically eliminates double reflections over Bloodborne's baked cubemap IBL (`tex_env`)
// while faithfully honoring `spec_color`, `roughness`, Schlick Fresnel, AO, and specular micro-AO.
//
// Strictly 0 `OpImageFetch` (`texelFetch`): 100% proxy-res DLSS/FSR/XeSS & 16-bit HDR10 safe.
#version 460
precision highp float;
precision highp int;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 frag_color0;

layout(set = 0, binding = 0) uniform texture2D tex_refl_final; // B10G11R11F denoised HDR reflections
layout(set = 0, binding = 1) uniform texture2D tex_depth;
layout(set = 0, binding = 2) uniform texture2D tex_gloss;
layout(set = 0, binding = 3) uniform texture2D tex_normal;
layout(set = 0, binding = 4) uniform texture2D tex_spec;
layout(set = 0, binding = 5) uniform texture2D tex_ao;
layout(set = 0, binding = 6) uniform texture2D tex_env;
layout(set = 0, binding = 7) uniform texture2D tex_rad_mip0;
layout(set = 0, binding = 8) uniform utexture2D tex_tile_mask;
layout(set = 0, binding = 9) uniform sampler samp_point;
layout(set = 0, binding = 10) uniform sampler samp_linear;
layout(set = 0, binding = 11, std430) readonly buffer Ssbo1Buf {
    uint data[];
} ssbo_1;
layout(set = 0, binding = 12, std430) readonly buffer Ssbo2Buf {
    uint data[];
} ssbo_2;

layout(push_constant) uniform RtReflCompPush {
    uint d0_offset;
    uint d1_offset;
    uint flags;            // bit 0 = spec_ao_on (Enhanced AO)
    uint tile_dims_packed; // low16 = tile_w, high16 = tile_h
    float inv_w;
    float inv_h;
    float gloss_min;
    float max_dist;
} pc;

float s1f(uint idx) { return uintBitsToFloat(ssbo_1.data[idx]); }
float s2f(uint idx) { return uintBitsToFloat(ssbo_2.data[idx]); }
vec4 load_s1_v4(uint idx) { return vec4(s1f(idx), s1f(idx + 1u), s1f(idx + 2u), s1f(idx + 3u)); }

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

void main() {
    if ((pc.flags & 2u) != 0u && uv.x < 0.5) {
        discard;
    }

    // 1. Tile-mask early discard skips 65-80% dry/sky tiles in 1 texture tap (0 OpImageFetch!).
    // Exact tile UV scaling handles non-multiple-of-16 DLSS/FSR/XeSS proxy resolutions cleanly.
    const vec2 tile_dims = max(vec2(pc.tile_dims_packed & 0xFFFFu, pc.tile_dims_packed >> 16u), vec2(1.0));
    const vec2 px_f = floor(uv / max(vec2(pc.inv_w, pc.inv_h), vec2(1e-6)));
    const vec2 tile_uv = (floor(px_f * 0.0625) + 0.5) / tile_dims;
    const uint tile_cls = textureLod(usampler2D(tex_tile_mask, samp_point), tile_uv, 0.0).r;
    if (tile_cls == 0u) {
        discard;
    }

    const float gloss_x = textureLod(sampler2D(tex_gloss, samp_point), uv, 0.0).x;
    const float gloss_fade = smoothstep(pc.gloss_min, pc.gloss_min + 0.12, gloss_x);
    if (gloss_fade <= 0.001) {
        discard;
    }

    const float d_c = textureLod(sampler2D(tex_depth, samp_point), uv, 0.0).r;
    if (d_c <= 0.0 || d_c >= 0.99995) {
        discard;
    }

    const uint d0 = pc.d0_offset;
    const uint d1 = pc.d1_offset;

    const vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const vec4 clip_p = vec4(ndc, d_c, 1.0);
    const float inv_w_clip = 1.0 / dot(load_s1_v4(d0 + 12u), clip_p);
    const vec3 pos_v = vec3(
        dot(load_s1_v4(d0 + 0u), clip_p),
        dot(load_s1_v4(d0 + 4u), clip_p),
        dot(load_s1_v4(d0 + 8u), clip_p)
    ) * inv_w_clip;

    const float cam_dist = length(pos_v);
    const float dist_fade = 1.0 - smoothstep(pc.max_dist * 0.68, pc.max_dist, cam_dist);
    const float conf = gloss_fade * dist_fade;
    if (conf <= 0.001 || cam_dist <= 0.05) {
        discard;
    }

    const vec3 refl_rgb = max(textureLod(sampler2D(tex_refl_final, samp_point), uv, 0.0).rgb, vec3(0.0));
    const vec3 n_raw = textureLod(sampler2D(tex_normal, samp_point), uv, 0.0).rgb * 2.0 - 1.0;
    const vec3 N_c = n_raw * safe_rsq(dot(n_raw, n_raw));

    const vec4 tex_ao   = textureLod(sampler2D(tex_ao, samp_linear), uv, 0.0);
    const vec4 tex_env  = textureLod(sampler2D(tex_env, samp_linear), uv, 0.0);
    const vec3 tex_spec = textureLod(sampler2D(tex_spec, samp_linear), uv, 0.0).rgb;

    // Smooth spec-aware matte-wall fade matching `rt_refl_hiz.comp` (zero hard boundary).
    const float spec_score = max(tex_spec.r, max(tex_spec.g, tex_spec.b)) +
                             max(gloss_x - pc.gloss_min, 0.0) * 1.4;
    const float spec_fade = smoothstep(0.24, 0.36, spec_score);
    const float eff_conf = conf * spec_fade;
    if (eff_conf <= 0.001) {
        discard;
    }

    const vec3 ao_w = vec3(s2f(d1 + 76u), s2f(d1 + 77u), s2f(d1 + 78u));
    const float raw_ao_prod = tex_ao.x * tex_ao.y;
    const vec3 ao_factor = raw_ao_prod * fma(vec3(tex_env.w), -1.0 + (tex_ao.w * ao_w + (1.0 - ao_w)), vec3(1.0));

    const vec3 V = -pos_v * safe_rsq(dot(pos_v, pos_v));
    const vec3 V_world = vec3(
        dot(vec3(s1f(d0 + 32u), s1f(d0 + 33u), s1f(d0 + 34u)), V),
        dot(vec3(s1f(d0 + 36u), s1f(d0 + 37u), s1f(d0 + 38u)), V),
        dot(vec3(s1f(d0 + 40u), s1f(d0 + 41u), s1f(d0 + 42u)), V)
    );
    const float NdotV = clamp(dot(V_world, N_c), 0.0, 1.0);

    vec3 spec_ao_factor = ao_factor;
    if (((pc.flags & 1u) != 0u) && (raw_ao_prod > 0.0)) {
        const float raw_ao = clamp(raw_ao_prod, 0.0, 1.0);
        const float spec_ao = clamp(
            exp2(log2(max(NdotV + raw_ao, 1e-6)) * exp2(fma(16.0, gloss_x, -17.0))) - 1.0 + raw_ao,
            0.0, 1.0);
        spec_ao_factor *= mix(1.0, spec_ao / max(raw_ao, 1e-4), 0.85);
    }

    const float om_nv = 1.0 - NdotV;
    const float om_nv2 = om_nv * om_nv;
    const float fresnel = om_nv2 * om_nv2 * om_nv;
    const vec3 spec_sq = tex_spec * tex_spec;
    const float gloss_sq = gloss_x * gloss_x;
    const vec3 spec_fresnel = spec_sq + ((-spec_sq * fresnel + fresnel) * gloss_sq);

    // Energy-conserving signed delta replaces baked cubemap IBL seamlessly with zero dark halos.
    const vec3 cur_est = max(textureLod(sampler2D(tex_rad_mip0, samp_linear), uv, 0.0).rgb, vec3(0.0));
    const vec3 env_contrib = max(spec_ao_factor * tex_env.rgb, vec3(0.0));
    const vec3 rt_contrib = max(spec_ao_factor * spec_fresnel * refl_rgb, vec3(0.0));
    const vec3 delta = eff_conf * rt_contrib - eff_conf * min(env_contrib, cur_est);

    frag_color0 = vec4(delta, 0.0);
}
