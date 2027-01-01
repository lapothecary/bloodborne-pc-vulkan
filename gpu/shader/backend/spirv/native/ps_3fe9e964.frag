#version 460
#extension GL_EXT_samplerless_texture_functions : require
precision highp float;
precision highp int;

// Auxiliary data block
layout(push_constant) uniform AuxData {
    float xoffset;
    float yoffset;
    float xscale;
    float yscale;
    uvec4 ud_regs0;
    uvec4 ud_regs1;
    uvec4 ud_regs2;
    uvec4 ud_regs3;
    uvec4 buf_offsets0;
    uvec4 buf_offsets1;
    uvec2 buf_offsets2;
    uint motion_param;
    uint scene_size;
} push_data;

// Deferred IBL / SSR Ambient Combine 2-MRT — ps_3fe9e964
layout(early_fragment_tests) in;
layout(location = 0) in vec4 fs_in_attr0_p;
layout(location = 1) in vec4 fs_in_attr1_p;

layout(location = 0) out mediump vec4 frag_color0;
layout(location = 1) out mediump vec4 frag_color1;

layout(set = 0, binding = 0, std430) readonly buffer ssbo_1_buf { uint data[]; } ssbo_1;
layout(set = 0, binding = 1, std430) readonly buffer ssbo_2_buf { uint data[]; } ssbo_2;

layout(set = 0, binding = 2) uniform texture2D fs_img0;
layout(set = 0, binding = 3) uniform texture2D fs_img1;
layout(set = 0, binding = 4) uniform texture2D fs_img2;
layout(set = 0, binding = 5) uniform texture2D fs_img3;
layout(set = 0, binding = 6) uniform texture2D fs_img4;
layout(set = 0, binding = 7) uniform texture2D fs_img5;
layout(set = 0, binding = 8) uniform texture2D fs_img6;
layout(set = 0, binding = 9) uniform texture2D fs_img7;
layout(set = 0, binding = 10) uniform sampler fs_samp0;
layout(set = 0, binding = 11) uniform sampler fs_samp1;
layout(set = 0, binding = 12) uniform sampler fs_samp2;
layout(set = 0, binding = 13) uniform sampler fs_samp3;

float s1f(uint i) { return uintBitsToFloat(ssbo_1.data[i]); }
float s2f(uint i) { return uintBitsToFloat(ssbo_2.data[i]); }
vec4 load_s1_v4(uint i) { return vec4(s1f(i), s1f(i + 1u), s1f(i + 2u), s1f(i + 3u)); }

float safe_rsq(float x) {
    return (x > 0.0) ? inversesqrt(max(x, 1.17549435e-38)) : 0.0;
}

void main() {
    vec2 uv = fs_in_attr1_p.xy;
    float depth = textureLod(sampler2D(fs_img1, fs_samp0), uv, 0.0).x;
    if (depth >= 0.999999) {
        frag_color1 = vec4(0.0, 0.0, 0.0, 1.0);
        frag_color0 = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    uint u0 = push_data.buf_offsets0.x;
    uint d0 = bitfieldExtract(u0, 0, 8) >> 2u;
    uint d1 = bitfieldExtract(u0, 8, 8) >> 2u;

    float gloss_x = textureLod(sampler2D(fs_img0, fs_samp0), uv, 0.0).x;
    mediump vec4 tex_ao   = textureLod(sampler2D(fs_img4, fs_samp2), uv, 0.0);
    mediump vec4 tex_env  = textureLod(sampler2D(fs_img5, fs_samp0), uv, 0.0);
    mediump float ssr_mip = min(6.0, 6.5 - gloss_x * 6.5);
    mediump vec4 tex_ssr  = textureLod(sampler2D(fs_img6, fs_samp3), uv, ssr_mip);
    mediump vec3 tex_diff = textureLod(sampler2D(fs_img7, fs_samp0), uv, 0.0).xyz;

    mediump vec3 ao_w = vec3(s2f(d1 + 76u), s2f(d1 + 77u), s2f(d1 + 78u));
    mediump float raw_ao_prod = tex_ao.x * tex_ao.y;
    mediump vec3 ao_factor = raw_ao_prod * fma(vec3(tex_env.w), -1.0 + (tex_ao.w * ao_w + (1.0 - ao_w)), vec3(1.0));

    bool has_ssr = (tex_ssr.w > 0.0);
    bool spec_ao_on = (((push_data.buf_offsets2.y >> 24u) & 0x01u) != 0u) && (raw_ao_prod > 0.0);
    // Byte 0 of buf_offsets2.y (`buf_offsets[36]`): dev test baked DOL1/DOL2 + flat IBL attenuation
    // (0 = 100% vanilla default; 255 = 0% baked diffuse lightmap/IBL for pure RT-GI lighting tests).
    // Bit 22 of buf_offsets2.y (`buf_offsets[38] & 0x40`): PT-3B Path Tracer strips 100% of stale
    // 2015 flat specular cubemap (`env_spec_scale = 0.0`) so Path Tracer owns 100% of specular IBL.
    const mediump float baked_scale =
        1.0 - float(push_data.buf_offsets2.y & 0xFFu) * (1.0 / 255.0);
    const bool pt_strip_env_spec = (((push_data.buf_offsets2.y >> 22u) & 0x01u) != 0u);
    const mediump float env_spec_scale =
        pt_strip_env_spec ? 0.0 : mix(0.25, 1.0, baked_scale);

    mediump vec3 env_ssr = tex_env.xyz * env_spec_scale;
    mediump vec3 spec_ao_factor = ao_factor;
    if (has_ssr || (spec_ao_on && dot(env_ssr, env_ssr) > 0.0)) {
        vec3 tex_nrm = textureLod(sampler2D(fs_img2, fs_samp1), uv, 0.0).xyz;
        vec4 clip_p = vec4(fs_in_attr0_p.xy, depth, 1.0);
        float inv_w = 1.0 / dot(load_s1_v4(d0 + 12u), clip_p);
        vec3 pos_v = vec3(
            dot(load_s1_v4(d0 + 0u), clip_p),
            dot(load_s1_v4(d0 + 4u), clip_p),
            dot(load_s1_v4(d0 + 8u), clip_p)
        ) * inv_w;
        vec3 V = -pos_v * safe_rsq(dot(pos_v, pos_v));

        vec3 N_unorm = fma(vec3(2.0), tex_nrm, vec3(-1.0));
        vec3 N = N_unorm * safe_rsq(dot(N_unorm, N_unorm));
        vec3 V_world = vec3(
            dot(vec3(s1f(d0 + 32u), s1f(d0 + 33u), s1f(d0 + 34u)), V),
            dot(vec3(s1f(d0 + 36u), s1f(d0 + 37u), s1f(d0 + 38u)), V),
            dot(vec3(s1f(d0 + 40u), s1f(d0 + 41u), s1f(d0 + 42u)), V)
        );
        float NdotV = clamp(dot(V_world, N), 0.0, 1.0);

        if (has_ssr) {
            mediump vec3 tex_spec = textureLod(sampler2D(fs_img3, fs_samp0), uv, 0.0).xyz;
            mediump float om_nv = 1.0 - NdotV;
            mediump float om_nv2 = om_nv * om_nv;
            mediump float fresnel = om_nv2 * om_nv2 * om_nv;
            mediump vec3 spec_sq = tex_spec * tex_spec;
            mediump float gloss_sq = gloss_x * gloss_x;
            mediump vec3 spec_fresnel = spec_sq + ((-spec_sq * fresnel + fresnel) * gloss_sq);
            env_ssr = tex_ssr.w * (spec_fresnel * tex_ssr.xyz - env_ssr) + env_ssr;
        }

        if (spec_ao_on && dot(env_ssr, env_ssr) > 0.0) {
            // Lagarde / Frostbite Specular Micro-Occlusion: suppresses glowing grazing specular inside crevices
            float raw_ao = clamp(float(raw_ao_prod), 0.0, 1.0);
            float spec_ao = clamp(exp2(log2(max(NdotV + raw_ao, 1e-6)) * exp2(fma(16.0, gloss_x, -17.0))) - 1.0 + raw_ao, 0.0, 1.0);
            mediump float ao_scale = mix(1.0, spec_ao / max(raw_ao, 1e-4), 0.85);
            spec_ao_factor *= ao_scale;
        }
    }

    frag_color1 = vec4(spec_ao_factor * env_ssr, 1.0);
    frag_color0 = vec4(tex_diff * (ao_factor * baked_scale), 1.0);
}
